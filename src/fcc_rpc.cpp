// ============================================================================
// fcc_rpc.cpp — 通用 RPC 分发器实现
//
// 域:
//   app     — info / exit / screenshot / refresh_thumb / i18n
//   env     — get / set / list / dump  (Env 单例桥)
//   ui      — actions / trigger / trigger_sync (所有模式所有UI功能)
//   capture — 截屏录屏(#10880): state/start/stop/toggle/screenshot/panel
//   overlay — kinds / list / add / remove / clear / set_kind /
//             set_inverted / set_points (属性线框, overlay_rpc.cpp)
//   particle — particle_registry.cpp (emitters.add/remove/clear, select_type/
//              variant, set_pixels/set_mesh, set_params, info, ensure_slots...)
//   fbx     — load/unload/info/pause/speed/loop/seek/anim/orbit/auto_rotate/
//             mesh_snapshot (fbx_rpc.cpp)
//   model   — 模型浏览/渲染域 (model_rpc.cpp): fbx_load/fbx_list/
//             fbx_model(材质+贴图)/fbx_anim(含受影响模型)/render(fbx+粒子
//             模型, 指针/png) — 插件/lua返回指针, debug-server返回json或png
//   shader  — set_inject/info (Lua运行时GLSL注入, @LUA_INJECT:hook标记
//             行整行替换 + 热重载组 ≤500ms 重编译; 全局通用非粒子专用)
//   fs      — 全屏粒子层: list(列举FS发射器+状态, 转发particle域) /
//             screenshot(FS层渲染内容截图, path=写文件否则png_b64返回)
//   fpk     — 资源包: info / scan / exists
//   market  — 插件/扩展市场(设置「扩展」页同源): search / download /
//             remove / status
//   plugin  — 插件枚举与插件API调用(#9647): list(已加载插件清单) /
//             rpc_domains(插件注册的扩展RPC域) / call(定向调用插件API)
//   sky     — (#2663 sky域调试RPC已随十二轮后调试清理移除; 轨迹显示走
//             weather.cloudTrailDebug overlay)
//             (场GPU回读统计+可选PGM落盘) — 无头验证渐渐生成/驱散全链路
//
// 结果缓冲: thread_local — lua worker 线程与 debug-server 每连接线程互不干扰。
// ============================================================================
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "fcc_rpc.h"
#include "env.h"
#include "engine/engine_rpc.h"   // node 域(refine-plan P0): engineRpcDispatch

#include <nlohmann/json.hpp>
#include <cstring>
#include <string>

#include "viewer.h"   // g_viewer.shouldExit (app.exit 安全异步退出)
#include "watchdog.h"   // (#3335) app.exit 退出守卫 armExitGuard
#include "i18n.h"     // app.i18n 翻译查询(trIn)
#include "log.h"
#include "dx11_context.h" // (#2281 C2) dx11ShaderCreateGateStats (perf.stats)
#include "adaptive_quality.h" // (#2517) particle域旁路态门(fastRenderBypass)
#include "input_handler.h" // ui域 — isKnownUIAction/queueUIAction/
#include "ui_automation.h" // ui域 — 通用UI自动化(query/input, #2432)
                            // executeUIActionNow(所有模式所有UI功能调用)
#include "capture_recorder.h" // capture域 — 截屏录屏控制与状态(#10880)
#include "main_dispatch.h" // mainThreadSync(ui.trigger_sync主线程执行)
#include "platform_win32.h" // (#16628) fccSetCursorHidden/fccCursorHidden(ui域光标)
#include "autostart.h"      // (#16627) autostartSet/autostartIsRegistered(autostart域)
#ifdef _WIN32
#include "tray_icon.h"      // (#3415) tray域(trayInstall等; 须全局作用域,勿入匿名namespace)
#endif
#include "keybind_system.h" // keybinds().actions() 动作清单
#include "image_ops.h"      // app.open_blank — showImage
#include "image_list.h"     // app.open_blank — images.addFile/indexOfPath
#include "vendored_stb_write.h"// app.open_blank — 空白PNG编码
#include <algorithm>        // std::clamp
#include "hot_reload_error.h" // ui.reload_error → 报错窗口(reportError)
#include "photo_editor/editor.h" // editor::isEditorActive (ui域上下文)
#include "fx_curve_mask.h"       // (#2730) sky域取证: 线框槽激活态 fxcurvemask::active
#include "shader_manager.h" // shader域 — Lua运行时注入/热更新
#include "fpk.h"
#include "plugin_market.h"  // market域(扩展页同源: GitHub搜索/下载安装)
#include "ext_pay.h"        // extpay域 — 插件/扩展单独付费(注册表记录/声明/对话框)
#include "pay/pay_site.h"   // paysite域 — fcc.zyfun.com 订单上传/查询(#2625)
#include "hot_reload.h"     // hotreload域 — 热重载/Shader编译状态查询(#2077)
#include "settings_ui.h"    // market域 — addLocalPkgDir/removeLocalPkgDir/
                            // localPkgDirs(本地扩展目录管理; UI「添加本地
                            // 扩展」同源 #9320)
#include "plugins/plugin_host.h"  // v34: 扩展RPC域桥(PluginHost::extRpcBridge)
#include "debug_server.h"   // app.restart/screenshot_file —
                            // debug-server API 的进程内等价实现(HTTP/lua同源)
#include "fcc_version.h"    // app.info 对齐 /health 需 version 字段
#include "sfx_file.h"       // audio域(WAV/OGG→XAudio2文件播放)
#include "weather_system.h" // ocean域 — 海洋参数/状态读取与线框开关 (#2218)
#include "dx11_ocean.h"     // ocean域 — oceanHorizonV (#2218)
#include "dx11_ocean_fft.h" // ocean域 — FFT级联参数/位移法线图回读 (#2218)
#include "dx11_ocean_grid.h" // ocean域 — 网格结构快照 (#2218)
#include "dx11_ripples.h"   // ripples域 — 注入链路统计 (#2527)
#include "dx11_sky.h"       // sky域 — 云轨迹笔迹注入/状态取证 (#2730)
#include "softbody_render.h" // perf域 — 帧分项/FPS/进程聚合快照 (#2247)
#include "airwave.h"        // airwave域 — 声浪事件/驱散开关(无UI, 仅RPC)
#include "cursor_cross.h"   // cursor域 — 十字定位光标(#2299)
#include "gpu_profiler.h"     // perf域 — GPU pass级3s窗口快照 (#2247)

#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>   // app.original_image 文件探测
#include <fstream>
#include <thread>       // capture.screenshot 轮询等待
#include <vector>
#include "str_convert.h"  // fcc::utf8ToWide (中文路径)
#include "stb_image.h"    // stbi_info_from_memory (原图头探测)

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // GetTempPathA (app.screenshot 默认路径)
#include "math_const.h"   // refine4 P1-4: PI 常量单源
#endif

// ---- audio 域 — 通用文件音频播放(WAV/OGG→XAudio2) ----
// play路径解析: 相对路径基于exe目录(扩展资产布局); OGG异步解码完成自动开播
namespace {
bool rpcAudio(const char* op, const nlohmann::json& args, nlohmann::json& out) {
    if (!strcmp(op, "play")) {
        std::string path = args.value("path", "");
        if (path.empty()) { out["error"] = "play: path required"; return true; }
        float vol = args.value("volume", 1.0f);
        bool loop = args.value("loop", false);
        int id = 0;
        if (args.contains("x") && args.contains("y")) {
            // 3D空间化播放(2D声像+距离衰减; 坐标=调用方世界系)
            id = fccaudio::playAt(path.c_str(), vol, loop,
                                  (float)args["x"].get<double>(),
                                  (float)args["y"].get<double>());
        } else {
            id = fccaudio::play(path.c_str(), vol, loop);
        }
        // ok判定: id!=0(负数=MIDI通道id, 与XAudio正数空间隔离#9602b;
        // 旧判id>0会把MIDI成功播放误报fail → 扩展侧bgmId永不赋值=调音量
        // 链路断裂的另一半根因)
        out["ok"] = id != 0;
        out["id"] = id;
        if (id == 0) out["error"] = "play: init failed or bad file";
        return true;
    }
    if (!strcmp(op, "pos")) {
        // 移动已定位声源{id,x,y}(实时重算衰减/声像)
        if (!args.contains("id") || !args.contains("x") ||
            !args.contains("y")) {
            out["error"] = "pos: id/x/y required";
            return true;
        }
        bool any = fccaudio::updatePos((int)args["id"].get<int64_t>(),
                                       (float)args["x"].get<double>(),
                                       (float)args["y"].get<double>());
        out["ok"] = any;
        if (!any) out["error"] = "pos: no live spatial channel";
        return true;
    }
    if (!strcmp(op, "listener")) {
        // 听者/衰减参数{x?,y?,ref_dist?,rolloff?,pan_range?}(缺省保留现值;
        // 变更自动刷新全部已定位声源)
        fccaudio::SpatialListener sl = fccaudio::listener();
        if (args.contains("x")) sl.x = (float)args["x"].get<double>();
        if (args.contains("y")) sl.y = (float)args["y"].get<double>();
        if (args.contains("ref_dist"))
            sl.refDist = std::max(1e-3f,
                                  (float)args["ref_dist"].get<double>());
        if (args.contains("rolloff"))
            sl.rolloff = std::max(0.0f,
                                  (float)args["rolloff"].get<double>());
        if (args.contains("pan_range"))
            sl.panRange = std::max(1e-3f,
                                   (float)args["pan_range"].get<double>());
        fccaudio::setListener(sl);
        out["ok"] = true;
        out["listener"] = {{"x", sl.x},   {"y", sl.y},
                           {"ref_dist", sl.refDist}, {"rolloff", sl.rolloff},
                           {"pan_range", sl.panRange}};
        return true;
    }
    if (!strcmp(op, "stop")) {
        fccaudio::stop((int)args.value("id", 0));
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "stop_all")) {
        fccaudio::stopAll();
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "volume")) {
        if (!args.contains("value")) { out["error"] = "volume: value required"; return true; }
        bool any = fccaudio::setVolume((int)args.value("id", 0),
                                       (float)args["value"].get<double>());
        out["ok"] = any;
        if (!any) out["error"] = "volume: no live channel";
        return true;
    }
    if (!strcmp(op, "master")) {
        if (args.contains("value"))
            fccaudio::setMasterVolume((float)args["value"].get<double>());
        out["ok"] = true;
        out["value"] = fccaudio::masterVolume();
        return true;
    }
    if (!strcmp(op, "status")) {
        out["ok"] = true;
        out["ready"] = fccaudio::ready();
        out["master"] = fccaudio::masterVolume();
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& c : fccaudio::channels()) {
            arr.push_back({{"id", c.id}, {"path", c.path},
                           {"volume", c.volume}, {"loop", c.loop},
                           {"playing", c.playing}, {"midi", c.midi},
                           {"pos", c.pos}, {"duration", c.duration}});
        }
        out["channels"] = arr;
        return true;
    }
    out["error"] = std::string("audio: unknown op '") + op + "'";
    return true;
}
} // namespace

// ---- 第二部分(particle/fbx/overlay 域)在独立翻译单元注册, 保持本文件精简 ----
// 返回 true=已处理(out 填充结果); false=域不存在(由本文件回 error)
namespace fccrpc {
bool rpcParticle(const char* op, const nlohmann::json& args, nlohmann::json& out);
bool rpcFbx(const char* op, const nlohmann::json& args, nlohmann::json& out);
bool rpcOverlay(const char* op, const nlohmann::json& args, nlohmann::json& out);
bool rpcPhysics(const char* op, const nlohmann::json& args, nlohmann::json& out); // 本图物理参数域
bool rpcEditor(const char* op, const nlohmann::json& args, nlohmann::json& out); // 照片编辑器域
bool rpcMedia(const char* op, const nlohmann::json& args, nlohmann::json& out);
bool rpcVideo(const char* op, const nlohmann::json& args, nlohmann::json& out); // 视频播放控制域(video_rpc.cpp)
bool rpcModel(const char* op, const nlohmann::json& args, nlohmann::json& out); // 模型浏览/渲染域
bool rpcXgl(const char* op, const nlohmann::json& args, nlohmann::json& out);   // Lua自注册渲染/计算管线
bool rpcLlm(const char* op, const nlohmann::json& args, nlohmann::json& out);   // 大模型域(llm/llm_agent.cpp)
bool rpcNet(const char* op, const nlohmann::json& args, nlohmann::json& out);    // 网络域(net_rpc.cpp: TCP/WebSocket)
bool rpcCursor(const char* op, const nlohmann::json& args, nlohmann::json& out); // 十字定位光标域(cursor_cross.cpp)
} // namespace fccrpc

// ---- shader 域 — Lua 运行时 Shader 注入/热更新 (全局通用, 非粒子专用) ----
// 能力矩阵: lua 经本域提交 GLSL 代码片段 → shader 源标记行
// (@LUA_INJECT:hook)整行替换 → 所属热重载组 ≤500ms 内重编译(内容寻址缓存
// 自动失效; 编译失败由各组 rebuild 兜底保留旧 program, 画面不崩)。
// 与文件热重载正交共存: shader 文件改动/注入改动任一触发重建,
// getSource 每次重新拼接(文件新内容+当前注入)。
namespace {
bool rpcShader(const char* op, const nlohmann::json& args, nlohmann::json& out) {
    if (!strcmp(op, "inject_batch_begin") || !strcmp(op, "inject_batch_end")) {
        // (#2613) 装载期注入批量屏障(RPC通路供lua宿主DLL调用) — begin/end
        // 配对包住一批 set_inject(启动脚本/扩展包装载), 屏障期拼接签名冻结
        // 杜绝半注册中间态源进编译管线(键漂移=首跑现场冷编译根因)。
        bool begin = !strcmp(op, "inject_batch_begin");
        unsigned gen = begin ? shaderMgr::beginInjectBatch()
                             : (shaderMgr::endInjectBatch(), shaderMgr::injectGen());
        out["ok"] = true;
        out["gen"] = gen;
        return true;
    }
    if (!strcmp(op, "set_inject")) {
        // args: {hook, code?, id?} — code 缺省/null/空串 = 清除该hook该属主;
        // id = 属主槽位(同hook多脚本并存, 缺省""=legacy单槽)
        std::string hook = args.value("hook", "");
        if (hook.empty()) {
            out["error"] = "set_inject: missing hook";
            return true;
        }
        std::string code = args.value("code", "");
        std::string owner = args.value("id", "");
        unsigned gen = shaderMgr::setLuaInject(hook.c_str(), code.c_str(),
                                               owner.c_str());
        // #9628: 提交者脚本路径(lua宿主自动注入_caller) — 扩展着色器编译
        // 状态归属(设置页扩展行"编译中/已启用"); 手动RPC/HTTP无_caller忽略。
        std::string injCaller = args.value("_caller", "");
        if (!injCaller.empty())
            shaderMgr::setInjectOwnerCaller(owner.c_str(), injCaller.c_str());
        out["ok"] = true;
        out["gen"] = gen;
        out["cleared"] = code.empty();
        // 生效链: pollHotReload(主线程, ≤500ms 节流) 收组 → rebuild →
        // 重新 getSource(拼接注入) → 内容寻址重编译。
        out["apply"] = "async (<=500ms via pollHotReload group rebuild)";
        return true;
    }
    if (!strcmp(op, "info")) {
        // 注入表 + 热重载诊断
        nlohmann::json inj = nlohmann::json::parse(shaderMgr::getLuaInjectsJson(),
                                                    nullptr, false);
        out["injects"] = inj.is_discarded()
                             ? nlohmann::json::object() : std::move(inj);
        out["content_version"] = shaderMgr::version();
        out["reload_count"] = shaderMgr::reloadCount();
        return true;
    }
    out["error"] = std::string("shader: unknown op '") + op + "'";
    return true;
}
} // namespace

namespace {

nlohmann::json parseArgs(const char* jsonArgs) {
    if (!jsonArgs || !jsonArgs[0]) return nlohmann::json::object();
    try {
        auto j = nlohmann::json::parse(jsonArgs, nullptr, false);
        if (j.is_discarded() || !j.is_object()) return nlohmann::json::object();
        return j;
    } catch (...) {
        return nlohmann::json::object();
    }
}

// ---- app 域 ----
bool rpcApp(const char* op, const nlohmann::json& args, nlohmann::json& out) {
    if (!strcmp(op, "info")) {
        // 与 GET /health 字段对齐 (status/version/app.*)
        Env::JsonRef dump = Env::instance().dumpJson("app.");
        out = dump;
        out["status"] = "ok";
        out["version"] = std::string(FCC_VERSION_STR);
        out["debugServerPort"] = Env::instance().debugServerPort;
        return true;
    }
    if (!strcmp(op, "gpu_tier")) {
        // (#2706风主令) 特效默认关闭门槛核对 — 本机适配器分档清单 + 合成用例
        // (args.cases=[{name,vendor,dedicated},...] 纯型号判定, 无 GPU 机器也可测)
        out["fxLowEndGpu"] = dx11FxLowEndGpu();  // true=不超过HD Graphics 520→特效默认无
        out["lowEndGpu"] = dx11LowEndGpu();      // #2678 呈现性能判据(语义不同, 保持)
        std::vector<Dx11AdapterInfo> ads;
        dx11EnumerateHardwareAdapters(ads);
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& a : ads) {
            arr.push_back({{"name", a.nameUtf8}, {"vendor", a.vendorId},
                           {"device", a.deviceId}, {"dedicated", a.dedicated},
                           {"at_or_below_hd520", a.atOrBelowHd520}});
        }
        out["adapters"] = arr;
        if (args.contains("cases") && args["cases"].is_array()) {
            nlohmann::json res = nlohmann::json::array();
            for (const auto& c : args["cases"]) {
                std::string nm = c.value("name", "");
                unsigned long ven = (unsigned long)c.value("vendor", 0x8086);
                unsigned long long ded =
                    (unsigned long long)c.value("dedicated", 0);
                std::wstring wname = fcc::utf8ToWide(nm);
                res.push_back({{"name", nm},
                               {"at_or_below_hd520",
                                dx11FxAdapterAtOrBelowHD520(ven, wname.c_str(),
                                                            ded)}});
            }
            out["cases"] = res;
        }
        return true;
    }
    if (!strcmp(op, "restart")) {
        // debug-server API lua 等价 — 与 GET|POST /restart 同源。
        // args.args 非空 = 新参数串(绝对exe路径+args); 空 = 原命令行重放。
        std::string newArgs = args.value("args", "");
        std::string launchCmd, workDir, err;
        if (!debugServerRestartProcess(newArgs, launchCmd, workDir, err)) {
            out["error"] = err;
            return true;
        }
        out["ok"] = true;
        out["restarting"] = true;
        out["delay_s"] = 2;
        out["workdir"] = workDir;
        out["launch"] = launchCmd;
        return true;
    }
    if (!strcmp(op, "original_image")) {
        // (#2299) 当前图片原图元数据{path,w,h,bytes}(头探测不解码)。
        // 大模型取原图路径给read工具查看; 原图字节走HTTP /original_image。
        std::string src = g_viewer.currentSource;
        if (src.empty()) { out["error"] = "no image loaded"; return true; }
        std::error_code ec;
        auto wsrc = fcc::utf8ToWide(src);
        if (!std::filesystem::exists(wsrc, ec)) {
            out["error"] = "source file not found";
            out["path"] = src;
            return true;
        }
        int iw = 0, ih = 0, ic = 0;
        {
            std::ifstream f(wsrc, std::ios::binary);
            std::vector<uint8_t> head(65536, 0);  // 覆盖JPEG EXIF后的SOF段
            f.read((char*)head.data(), head.size());
            size_t got = (size_t)f.gcount();
            if (got > 0) head.resize(got);
            stbi_info_from_memory(head.data(), (int)head.size(), &iw, &ih, &ic);
        }
        uintmax_t sz = std::filesystem::file_size(wsrc, ec);
        out["path"] = src;
        out["w"] = iw;
        out["h"] = ih;
        out["bytes"] = (unsigned long long)(ec ? 0 : sz);
        out["note"] = "原图可用read工具查看(自动降分辨率)";
        return true;
    }
    if (!strcmp(op, "screenshot_file")) {
        // debug-server API lua 等价 — 与 GET /screenshot 同源
        // (区域抓帧, 默认 viewer.imgRect; fmt png|bmp; 同步阻塞≤2.5s)。
        std::string path = args.value("path", "");
        if (path.empty()) { out["error"] = "screenshot_file: missing 'path'"; return true; }
        bool explicitRect = args.contains("x") || args.contains("y") ||
                            args.contains("w") || args.contains("h");
        int x = args.value("x", 0), y = args.value("y", 0);
        int w = args.value("w", 0), h = args.value("h", 0);
        std::string fmt = args.value("fmt", "png");
        int ow = 0, oh = 0;
        std::string err;
        if (!debugServerScreenshotToFile(path, fmt, explicitRect,
                                         x, y, w, h, &ow, &oh, err)) {
            out["error"] = err;
            return true;
        }
        out["ok"] = true;
        out["path"] = path;
        out["w"] = ow;
        out["h"] = oh;
        return true;
    }
    if (!strcmp(op, "exit")) {
        // 安全异步退出: 置标志由主循环走正常清理路径(HTTP/lua 线程禁止
        // 直接 ExitProcess — 会跳过 GL/DX 资源回收与配置落盘)
        // (#3335) 退出守卫: HTTP线程武装 — 主循环卡死时 shouldExit 无人
        // 消费, 8s 后看门狗硬终止兑现退出。
        g_viewer.shouldExit = true;
        watchdog::armExitGuard(0, 8000);
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "screenshot")) {
        // 下一帧Present前回读backbuffer(含ImGui面板)→PNG
        // path须ASCII(stb走fopen); 省略时默认 %TEMP%/fcc_shot.png
        std::string path = args.value("path", "");
        if (path.empty()) {
            char tmp[512];
            DWORD len = GetTempPathA(sizeof(tmp), tmp);
            path = (len > 0) ? std::string(tmp) + "fcc_shot.png"
                             : std::string("fcc_shot.png");
        }
        if (fccRequestScreenshot(path)) {
            out["ok"] = true;
            out["path"] = path;
            out["note"] = "captured at next frame Present";
        } else {
            out["error"] = "screenshot: invalid path";
        }
        return true;
    }
    if (!strcmp(op, "refresh_thumb")) {
        // (#13683) 缩略图强制刷新: 按当前渲染帧采集写 .fcc_cache jpg(含粒子/滤镜/线框等
        // GPU 合成特效)。path 缺省=当前图片; 非看图侧/编辑器模式内部回退删缓存+预览线程重建。
        std::string path = args.value("path", "");
        if (path.empty()) path = g_viewer.currentSource;
        if (path.empty()) { out["error"] = "refresh_thumb: no image"; return true; }
        capture::requestThumbnailUpdate(path);
        out["ok"] = true;
        out["path"] = path;
        out["note"] = "captured at next frame Present (250ms debounce)";
        return true;
    }
    if (!strcmp(op, "i18n")) {
        // #2400: action扩展(运行期注册/任意路径加载/列表/切换 — 插件/lua同源);
        // 无action=旧查询语义{key,lang?}(验证setTranslation端到端, trIn无副作用)。
        std::string action = args.value("action", "");
        if (action == "list") {
            out["languages"] = nlohmann::json::array();
            for (auto &p : I18n::instance().availableLanguages())
                out["languages"].push_back({{"code", p.first}, {"name", p.second}});
            return true;
        }
        if (action == "add_language") {
            std::string code = args.value("code", "");
            if (code.empty()) { out["error"] = "i18n add_language: missing 'code'"; return true; }
            I18n::instance().addLanguage(code, args.value("name", ""));
            out["ok"] = true;
            return true;
        }
        if (action == "add_translation") {
            std::string lang = args.value("lang", "");
            std::string key = args.value("key", "");
            if (lang.empty() || key.empty()) { out["error"] = "i18n add_translation: missing 'lang'/'key'"; return true; }
            I18n::instance().setTranslation(lang, key, args.value("value", ""));
            out["ok"] = true;
            return true;
        }
        if (action == "load_file") {
            std::string path = args.value("path", "");
            if (path.empty()) { out["error"] = "i18n load_file: missing 'path'"; return true; }
            out["ok"] = I18n::instance().loadLanguageFile(path, args.value("lang", ""));
            return true;
        }
        if (action == "set_language") {
            std::string code = args.value("code", "");
            if (code.empty()) { out["error"] = "i18n set_language: missing 'code'"; return true; }
            // 持久化属settings主线程域 → 主线程执行(与设置面板radio同语义)
            out["ok"] = fcc::mainThreadSync<bool>(
                [code] { return settingsSetLanguage(code); }, false);
            return true;
        }
        if (!action.empty()) { out["error"] = "i18n: unknown action '" + action + "'"; return true; }
        std::string key = args.value("key", "");
        std::string lang = args.value("lang", "");
        if (key.empty()) { out["error"] = "i18n: missing 'key'"; return true; }
        std::string useLang = lang.empty() ? I18n::instance().currentLanguageCode() : lang;
        out["key"] = key;
        out["lang"] = useLang;
        out["text"] = I18n::instance().trIn(useLang, key.c_str());
        return true;
    }
    if (!strcmp(op, "set_scale")) {
        // 图片显示缩放(自动化/debug-server; 等价滚轮缩放的终态)
        // {scale: 0.05..40} 同步 target+速度清零(无动画直接落位)
        float sc = args.value("scale", -1.0f);
        if (sc > 0.05f && sc < 40.0f) {
            g_viewer.scale = sc;
            g_viewer.targetScale = sc;
            g_viewer.zoomAnimating = false;
            g_viewer.zoomVelocity = 0;
            out["ok"] = true;
            out["scale"] = sc;
        } else {
            out["error"] = "set_scale: scale out of range (0.05, 40)";
        }
        return true;
    }
    if (!strcmp(op, "open_blank")) {
        // 创建空白图片并显示(LLM"打开空白图片画XX"用例入口)
        // {w=1024,h=768,color="#FFFFFF"} → 生成%TEMP%空白PNG → 加入列表并显示
        int w = args.value("w", 1024), h = args.value("h", 768);
        if (w < 8 || h < 8 || w > 16384 || h > 16384) {
            out["error"] = "open_blank: w/h must be in [8,16384]";
            return true;
        }
        uint8_t color[4] = {255, 255, 255, 255};
        if (args.contains("color")) {
            const auto& c = args["color"];
            if (c.is_string()) {
                std::string s = c.get<std::string>();
                auto hexv = [](char ch) -> int {
                    if (ch >= '0' && ch <= '9') return ch - '0';
                    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
                    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
                    return -1;
                };
                if (s.size() == 7 && s[0] == '#') {
                    int r = hexv(s[1]) * 16 + hexv(s[2]);
                    int g = hexv(s[3]) * 16 + hexv(s[4]);
                    int b = hexv(s[5]) * 16 + hexv(s[6]);
                    if (r >= 0 && g >= 0 && b >= 0) {
                        color[0] = (uint8_t)r; color[1] = (uint8_t)g;
                        color[2] = (uint8_t)b;
                    }
                }
            } else if (c.is_array() && c.size() >= 3) {
                color[0] = (uint8_t)std::clamp(c[0].get<double>(), 0.0, 255.0);
                color[1] = (uint8_t)std::clamp(c[1].get<double>(), 0.0, 255.0);
                color[2] = (uint8_t)std::clamp(c[2].get<double>(), 0.0, 255.0);
            }
        }
        // 生成PNG(任意线程) + 主线程入列显示
        std::vector<uint8_t> px((size_t)w * h * 4);
        for (size_t i = 0; i < (size_t)w * h; i++) {
            px[i*4+0] = color[0]; px[i*4+1] = color[1];
            px[i*4+2] = color[2]; px[i*4+3] = 255;
        }
        char tmp[MAX_PATH];
        DWORD len = GetTempPathA(sizeof(tmp), tmp);
        if (len == 0) { out["error"] = "open_blank: no temp dir"; return true; }
        std::string path = std::string(tmp) + "fcc_blank_" + std::to_string(w) +
                           "x" + std::to_string(h) + "_" +
                           std::to_string(GetCurrentProcessId()) + ".png";
        // stb写文件(ASCII路径, %TEMP%满足)
        if (!stbi_write_png(path.c_str(), w, h, 4, px.data(), w * 4)) {
            out["error"] = "open_blank: write png failed";
            return true;
        }
        int idx = fcc::mainThreadSync<int>(
            [&path] {
                if (!g_viewer.images.contains(fcc::utf8ToPath(path)))
                    g_viewer.images.addFile(fcc::utf8ToPath(path));
                int i = g_viewer.images.indexOfPath(fcc::utf8ToPath(path));
                if (i >= 0 && i != g_viewer.images.currentIndex())
                    showImage(i);
                return i;
            },
            -1);
        if (idx < 0) { out["error"] = "open_blank: add/navigate failed"; return true; }
        out["ok"] = true;
        out["path"] = path;
        out["idx"] = idx;
        out["w"] = w;
        out["h"] = h;
        return true;
    }
    if (!strcmp(op, "open_file")) {
        // 打开指定图片文件(自动化/debug-server: 加入列表并显示; open_blank
        // 的通用路径版 — 如看图模式验证 .fcc 文档画布标记合并)
        std::string path = args.value("path", "");
        if (path.empty()) { out["error"] = "open_file: missing 'path'"; return true; }
        int idx = fcc::mainThreadSync<int>(
            [&path] {
                if (!g_viewer.images.contains(fcc::utf8ToPath(path)))
                    g_viewer.images.addFile(fcc::utf8ToPath(path));
                int i = g_viewer.images.indexOfPath(fcc::utf8ToPath(path));
                if (i >= 0 && i != g_viewer.images.currentIndex())
                    showImage(i);
                return i;
            },
            -1);
        if (idx < 0) { out["error"] = "open_file: add/navigate failed"; return true; }
        out["ok"] = true;
        out["path"] = path;
        out["idx"] = idx;
        return true;
    }
    if (!strcmp(op, "help")) {
        // debug-server /help 同源帮助(LLM自发现全部API用)
        out = debugServerHelpJson();
        return true;
    }
    (void)args;
    out["error"] = std::string("app: unknown op '") + op + "'";
    return true;
}

// ---- env 域 ----
bool rpcEnv(const char* op, const nlohmann::json& args, nlohmann::json& out) {
    Env& env = Env::instance();
    if (!strcmp(op, "get")) {
        if (!args.contains("name")) { out["error"] = "env.get: missing 'name'"; return true; }
        Env::JsonRef v;
        if (!env.getJson(args["name"].get<std::string>(), v)) {
            out["error"] = "env.get: field not found: " + args["name"].get<std::string>();
            return true;
        }
        out["value"] = std::move(v);
        return true;
    }
    if (!strcmp(op, "set")) {
        if (!args.contains("name") || !args.contains("value")) {
            out["error"] = "env.set: missing 'name'/'value'"; return true;
        }
        if (!env.setJson(args["name"].get<std::string>(), args["value"])) {
            out["error"] = "env.set: failed (not found / read-only / type mismatch): "
                           + args["name"].get<std::string>();
            return true;
        }
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "list")) {
        out = env.listJson(args.value("prefix", ""));
        return true;
    }
    if (!strcmp(op, "dump")) {
        out = env.dumpJson(args.value("prefix", ""));
        return true;
    }
    out["error"] = std::string("env: unknown op '") + op + "'";
    return true;
}

// ---- capture 域 (截屏录屏控制与状态, #10880: debug-server/lua 可编程调用) ----
// 线程契约: capture 会话/面板操作须主线程(见 capture_recorder.h),
// 全部 op 经 mainThreadSync 在主线程执行(动作亦可用 ui.trigger 触发同名
// keybind action: screenshot / screenshot_fullscreen / toggle_recording /
// start_recording / stop_recording / toggle_capture_panel)。
static bool rpcCapture(const char* op, const nlohmann::json& args,
                       nlohmann::json& out) {
    if (!strcmp(op, "state")) {
        // 状态查询(主线程拼装; s_lastShotPathUtf8 等仅主线程读写)
        nlohmann::json st = fcc::mainThreadSync<nlohmann::json>([] {
            nlohmann::json r;
            r["recording"] = capture::isRecording();
            r["stopping"] = capture::isStopping();
            r["elapsedSec"] = capture::recordingElapsedSec();
            r["frames"] = capture::recordingFrames();
            r["panelOpen"] = capture::isPanelOpen();
            r["pluginAvailable"] = capture::pluginAvailable();
            r["lastScreenshot"] = capture::lastScreenshotPath();
            r["saveDir"] = g_config.captureSaveDir;
            r["resPreset"] = g_config.videoRecResPreset;  // 0=按比例, >0=锁定高度
            r["videoScale"] = g_config.videoRecScale;
            return r;
        }, nlohmann::json(), 2000);
        if (st.is_null()) {
            out["error"] = "capture.state: main thread busy (timeout)";
            return true;
        }
        out["state"] = std::move(st);
        return true;
    }
    if (!strcmp(op, "start") || !strcmp(op, "stop") || !strcmp(op, "toggle")) {
        // 录屏控制; stop 为异步收尾(后台线程排空+封装, 完成后 toast)
        // 值捕获(参见ui.trigger_sync注释; 同步等待下引用亦安全, 双保险)
        std::string opStr = op;
        nlohmann::json r = fcc::mainThreadSync<nlohmann::json>([opStr] {
            if (opStr == "start") capture::startRecording();
            else if (opStr == "stop") capture::stopRecording();
            else capture::toggleRecording();
            nlohmann::json r;
            r["ok"] = true;
            r["recording"] = capture::isRecording();
            return r;
        }, nlohmann::json(), 5000);
        if (r.is_null()) {
            out["error"] = "capture." + opStr + ": main thread busy (timeout)";
            return true;
        }
        out["ok"] = true;
        out["recording"] = r.value("recording", false);
        return true;
    }
    if (!strcmp(op, "screenshot")) {
        // 截图(screenshot动作语义: 视频模式=截帧, 非视频=渲染FB, 仅PNG)。
        // 非视频路径为延迟执行(Present前帧时点, 含UI回读契约#10881) —
        // 置请求后轮询等待完成(通常<30ms), 再取输出路径。
        bool trig = fcc::mainThreadSync<bool>([] {
            return executeUIActionNow("screenshot");
        }, false, 2000);
        if (!trig) {
            out["error"] = "capture.screenshot: main thread busy (timeout)";
            return true;
        }
        for (int i = 0; i < 60 && capture::isScreenshotPending(); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        nlohmann::json r = fcc::mainThreadSync<nlohmann::json>([] {
            nlohmann::json r;
            r["path"] = capture::lastScreenshotPath();
            return r;
        }, nlohmann::json(), 2000);
        out["ok"] = true;
        out["path"] = r.is_null() ? "" : r.value("path", "");
        return true;
    }
    if (!strcmp(op, "panel")) {
        // 设置面板开关: args {"open": bool}(缺省=切换)
        // 值捕获(mainThreadSync异步执行, 引用捕获悬挂=崩溃, 参见ui.trigger_sync)
        bool hasOpen = args.contains("open");
        bool openVal = hasOpen ? args.value("open", true) : false;
        nlohmann::json r = fcc::mainThreadSync<nlohmann::json>(
            [hasOpen, openVal] {
                bool open = hasOpen ? openVal : !capture::isPanelOpen();
                if (open != capture::isPanelOpen()) capture::togglePanel();
                nlohmann::json r;
                r["ok"] = true;
                r["panelOpen"] = capture::isPanelOpen();
                return r;
            }, nlohmann::json(), 2000);
        if (r.is_null()) {
            out["error"] = "capture.panel: main thread busy (timeout)";
            return true;
        }
        out["ok"] = true;
        out["panelOpen"] = r.value("panelOpen", false);
        return true;
    }
    if (!strcmp(op, "help")) {
        out["domain"] = "capture";
        out["ops"] = {"state", "start", "stop", "toggle", "screenshot",
                      "panel", "help"};
        out["state_fields"] = {"recording", "stopping", "elapsedSec", "frames",
                               "panelOpen", "pluginAvailable", "lastScreenshot",
                               "saveDir"};
        out["note"] = "actions also available via ui.trigger: screenshot, "
                      "screenshot_fullscreen, toggle_recording, "
                      "start_recording, stop_recording, toggle_capture_panel";
        return true;
    }
    out["error"] = std::string("capture: unknown op '") + op + "'";
    return true;
}

// ---- ui 域 (所有模式所有UI功能编程调用) ----
// 动作语义 = 键盘keybind action(input_handler.cpp分发链), 覆盖全部模式:
// 看图(导航/缩放/旋转/全屏)、视频(暂停/seek/速度/音量/截帧)、音乐、
// 线框编辑、照片编辑器(工具/选区/保存/退出)、粒子面板、设置窗口、
// 性能面板、驻留模式、退出等约80个动作(完整清单: ui.actions)。

// viewer上下文快照(动作执行后的变化/坐标信息; 主线程读)
static nlohmann::json viewerContextJson() {
    nlohmann::json c;
    auto& v = g_viewer;
    c["scale"] = v.scale;
    c["offsetX"] = v.offsetX;
    c["offsetY"] = v.offsetY;
    c["rotation"] = v.rotation;
    c["screenW"] = v.screenW;
    c["screenH"] = v.screenH;
    c["imageW"] = v.currentNaturalW;
    c["imageH"] = v.currentNaturalH;
    c["source"] = v.currentSource;
    c["index"] = v.images.currentIndex();
    c["count"] = (int)v.images.size();
    c["editorActive"] = editor::isEditorActive();
    // 图片显示区(屏幕像素) — 供截图比对
    Env::JsonRef r;
    if (Env::instance().getJson("viewer.imgRect", r) && r.is_array() &&
        r.size() >= 4)
        c["imgRect"] = r;
    return c;
}

bool rpcUi(const char* op, const nlohmann::json& args, nlohmann::json& out) {
    if (!strcmp(op, "actions")) {
        // 全部可调用动作(内置+插件注册): [{name,desc,category,fixed},...]
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& a : keybinds().actions()) {
            nlohmann::json e;
            e["name"] = a.name;
            e["desc"] = a.description;
            e["category"] = a.category;
            e["fixed"] = a.fixedBinding;
            // 当前绑定键(空=无绑定, 可自定义): 自动测试/远程核对快捷键语义
            e["shortcut"] = keybinds().shortcutForAction(a.name);
            arr.push_back(std::move(e));
        }
        out["actions"] = std::move(arr);
        out["count"] = (int)keybinds().actions().size();
        return true;
    }
    if (!strcmp(op, "trigger")) {
        // 异步触发: 入队下一帧主线程执行(非阻塞); 主线程调用时立即执行
        std::string action = args.value("action", "");
        if (action.empty()) { out["error"] = "ui.trigger: missing 'action'"; return true; }
        if (!isKnownUIAction(action)) {
            out["error"] = "ui.trigger: unknown action '" + action + "'";
            return true;
        }
        if (fcc::onMainThread()) {
            executeUIActionNow(action);
            out["ok"] = true; out["executed"] = true;
        } else {
            queueUIAction(action);
            out["ok"] = true; out["queued"] = true;
            out["note"] = "executes on main thread next frame";
        }
        return true;
    }
    if (!strcmp(op, "trigger_sync")) {
        // 同步触发: 主线程执行完成(或超时)才返回 — 自动化测试/脚本验证友好
        std::string action = args.value("action", "");
        int timeoutMs = args.value("timeout_ms", 500);
        if (timeoutMs < 0 || timeoutMs > 10000) timeoutMs = 500;
        if (action.empty()) { out["error"] = "ui.trigger_sync: missing 'action'"; return true; }
        if (!isKnownUIAction(action)) {
            out["error"] = "ui.trigger_sync: unknown action '" + action + "'";
            return true;
        }
        // 主线程执行+捕获执行后viewer上下文(变化/坐标信息)
        // action按值捕获: mainThreadSync超时路径已改取消式, 此处双保险
        // (旧实现超时后延迟执行悬挂[&action]引用=20261014-15三次崩溃根因)
        nlohmann::json ctxAfter = fcc::mainThreadSync<nlohmann::json>(
            [action] {
                bool ok = executeUIActionNow(action);
                nlohmann::json r;
                r["ok"] = ok;
                if (ok) r["context"] = viewerContextJson();
                return r;
            },
            nlohmann::json(), timeoutMs);
        if (ctxAfter.is_null() || !ctxAfter.value("ok", false)) {
            out["error"] = "ui.trigger_sync: main thread busy (timeout) or not executed";
            return true;
        }
        out["ok"] = true;
        out["executed"] = true;
        out["action"] = action;
        if (ctxAfter.contains("context"))
            out["context"] = std::move(ctxAfter["context"]);
        return true;
    }
    // 热重载报错独立窗口 — lua扩展重跑失败/hot_reload中心/
    // debug-server测试入口。args {label?, title?, text}; 标题宿主侧i18n拼接
    // (lua侧无翻译能力); reportError线程安全。
    if (!strcmp(op, "reload_error")) {
        std::string text = args.value("text", "");
        if (text.empty()) { out["error"] = "ui.reload_error: missing 'text'"; return true; }
        std::string title = args.value("title", "");
        if (title.empty()) {
            std::string label = args.value("label", "");
            title = std::string(_("重载失败")) + (label.empty() ? "" : ": " + label);
        }
        hotreload::reportError(title, text);
        // i18n: 失败toast宿主化(lua侧无翻译能力; 首条截断单行化
        // — ext/lua重跑生成代码经'toast'字段传入, 编程调用不传则不弹)
        std::string toast = args.value("toast", "");
        if (!toast.empty())
            // (#2893) toast=首条错误详情(动态) → 稳定身份键「重载失败」:
            // 点击「不再提示」按类屏蔽, 修正全文哈希随错误内容漂移反复弹
            g_viewer.showToast(std::string(_("重载失败")) + ": " + toast,
                               6.0, kToastColReloadFail, "重载失败");   // 失败橙
        out["ok"] = true;
        return true;
    }
    // 成功状态报告 — 仅报错窗口已打开时追加, 关闭状态静默丢弃不弹窗。
    // args {label?, text?, toast?}; 标题/默认正文宿主侧i18n; toast=true时
    // 弹"已重载: label"(ext/lua重跑完成语义)。
    if (!strcmp(op, "reload_info")) {
        std::string label = args.value("label", "");
        std::string title = std::string(_("重载成功")) +
                            (label.empty() ? "" : ": " + label);
        std::string text = args.value("text", "");
        if (text.empty()) text = _("已恢复, 当前使用最新版本");
        bool appended = hotreload::reportInfo(title, text);
        if (args.value("toast", false))
            // (#2893) label动态 → 稳定身份键「已重载」
            g_viewer.showToast(std::string(_("已重载")) +
                               (label.empty() ? "" : ": " + label),
                               3.0, kToastColReloadOk, "已重载");   // 成功绿
        out["ok"] = true;
        out["appended"] = appended;
        return true;
    }
    // ==== 通用 ImGui UI 自动化 (uia — 零硬编码任何面板/控件) ====
    // query=窗口树快照(名称/rect/flags/hover/focus); input=io事件队列注入
    // (click/dblclick/move/drag/wheel/key/text/wait 顺序脚本)。程序内事件
    // 不碰OS键鼠 — 与trigger(键鼠绑定动作)互补: 面板内任意控件可编程操作。
    if (!strcmp(op, "query") || !strcmp(op, "input"))
        return uia::rpc(op, args, out);
#ifdef _WIN32
    // (#16628) 鼠标光标隐藏/显示(退出fcc强制恢复由cleanupPlatformWin32兜底)
    if (!strcmp(op, "cursor_hide") || !strcmp(op, "cursor_show")) {
        fccSetCursorHidden(!strcmp(op, "cursor_hide"));
        out["ok"] = true;
        out["hidden"] = fccCursorHidden();
        return true;
    }
    if (!strcmp(op, "cursor_state")) {
        out["hidden"] = fccCursorHidden();
        return true;
    }
#endif
    out["error"] = std::string("ui: unknown op '") + op + "'";
    return true;
}

// ============================================================================
// (#16627) autostart 域 — 登录自启动注册(RPC通道)
// set: {enabled?, args?, all_users?}; is_registered: {all_users?}
// ============================================================================
static bool rpcAutostart(const char* op, const nlohmann::json& args, nlohmann::json& out) {
#ifdef _WIN32
    if (!strcmp(op, "set")) {
        bool enabled = args.value("enabled", true);
        std::string a = args.value("args", "");
        bool allUsers = args.value("all_users", false);
        out["ok"] = autostartSet(enabled, a.c_str(), allUsers);
        return true;
    }
    if (!strcmp(op, "is_registered")) {
        out["registered"] = autostartIsRegistered(args.value("all_users", false));
        return true;
    }
    if (!strcmp(op, "help")) {
        out["domain"] = "autostart";
        out["ops"] = {"set", "is_registered", "help"};
        out["set_fields"] = {"enabled(default true)", "args(extra exe args: --lua <script> / plugin subcommand)",
                             "all_users(true=HKLM需UAC提权, false=HKCU免提权)"};
        return true;
    }
#else
    (void)op; (void)args;
#endif
    out["error"] = std::string("autostart: unknown op '") + op + "'";
    return true;
}

// ── fs域: 全屏粒子(FS)层 debug-server API ───────────────────────────
// op "list": FS系统发射器清单+活跃数+世界域 (owner线程同步读)
// op "screenshot": args {path?, fmt?, x?,y?,w?,h?} — path=写文件;
//                  无path=png_b64返回(lua侧解码自存)。像素源=最近FS渲染帧。
static bool rpcFs(const char* op, const nlohmann::json& args,
                  nlohmann::json& out) {
    using nlohmann::json;
    if (!strcmp(op, "list")) {
        // 与 particle/fs_list 同实现(转发) — 两条入口语义一致
        return fccrpc::rpcParticle("fs_list", args, out);
    }
    if (!strcmp(op, "screenshot")) {
        std::string path = args.value("path", "");
        std::string fmt = args.value("fmt", "png");
        int x = args.value("x", 0), y = args.value("y", 0);
        int w = args.value("w", 0), h = args.value("h", 0);
        int ow = 0, oh = 0;
        std::string b64, err;
        if (!debugServerFsScreenshot(path, fmt, x, y, w, h,
                                     &ow, &oh, b64, err)) {
            out["error"] = err;
            return true;
        }
        out["ok"] = true;
        out["w"] = ow;
        out["h"] = oh;
        if (!path.empty()) out["path"] = path;
        else               out["png_b64"] = std::move(b64);
        return true;
    }
    if (!strcmp(op, "export_atlas")) {
        // atlas大纹理导出PNG — 与 particle/export_atlas 同实现
        return fccrpc::rpcParticle("export_atlas", args, out);
    }
    out["error"] = std::string("fs: unknown op '") + op + "'";
    return true;
}

static bool rpcFpk(const char* op, const nlohmann::json& args,
                   nlohmann::json& out) {
    if (!strcmp(op, "info")) {
        out["packs"] = fpk::packCount();
        out["files"] = fpk::fileCount();
        out["ready"] = fpk::ready();
        out["generation"] = fpk::generation();
        out["cache"] = fpk::cachePath();
        return true;
    }
    if (!strcmp(op, "scan")) {
        bool force = args.value("force", false);
        out["changed"] = fpk::scan(force);
        out["packs"] = fpk::packCount();
        out["files"] = fpk::fileCount();
        out["generation"] = fpk::generation();
        return true;
    }
    if (!strcmp(op, "exists")) {
        std::string path = args.value("path", "");
        if (path.empty()) {
            out["error"] = "exists: missing path";
            return true;
        }
        out["ok"] = fpk::vfsExists(path);
        out["dir"] = fpk::vfsDirExists(path);
        return true;
    }
    out["error"] = std::string("fpk: unknown op '") + op + "'";
    return true;
}

// ---- market 域 — 插件/扩展市场(#2059; 与设置「扩展」页同源) ----
// 能力一致性: UI按钮/插件/Lua(fcc.rpc)/debug-server(/rpc/market/*)同一入口,
// 无头安装与自动化测试可用。search/download 为异步任务(结果轮询 status)。
static bool rpcMarket(const char* op, const nlohmann::json& args,
                      nlohmann::json& out) {
    if (!strcmp(op, "search")) {
        // 触发 GitHub 搜索(fcc-plugin-*/fcc-extension-*); 结果经 status 轮询
        market::searchAsync();
        out["ok"] = true;
        out["note"] = "async; poll market.status";
        return true;
    }
    if (!strcmp(op, "download")) {
        // args.repo = "owner/repo" 或完整 URL; args.branch = 已知默认分支
        // (搜索结果/安装标记; 传入则跳过元信息API查询); busy 时忽略(单任务串行)
        std::string repo = args.value("repo", args.value("url", ""));
        if (repo.empty()) {
            out["error"] = "market.download: missing 'repo'";
            return true;
        }
        std::string branch = args.value("branch", "");
        bool started = market::downloadAsync(repo, branch);
        out["ok"] = started;
        if (!started) out["busy"] = true;
        out["note"] = "async; poll market.status";
        return true;
    }
    if (!strcmp(op, "cancel")) {
        // 请求取消当前下载任务(net层分块间+落盘逐文件生效, 半装产物清理)
        market::cancelDownload();
        out["ok"] = true;
        out["note"] = "async; poll market.status";
        return true;
    }
    if (!strcmp(op, "remove")) {
        // 删除已安装的非内置插件/扩展; busy 时忽略(单任务串行)
        // args: kind="extension"(默认)|"plugin", name=扩展包名|插件dll文件名
        std::string kind = args.value("kind", "extension");
        std::string name = args.value("name", "");
        if (name.empty()) {
            out["error"] = "market.remove: missing 'name'";
            return true;
        }
        if (kind == "extension") {
            market::removeAsync(market::RmKind::Extension, name);
        } else if (kind == "plugin") {
            market::removeAsync(market::RmKind::Plugin, name);
        } else {
            out["error"] = "market.remove: bad 'kind' (extension|plugin)";
            return true;
        }
        out["ok"] = true;
        out["note"] = "async; poll market.status";
        return true;
    }
    if (!strcmp(op, "add_local")) {
        // 添加本地目录为扩展/插件(设置「扩展」页[添加本地扩展]同源#9320;
        // 自动识别: 递归含*.lua→扩展(即时运行期装载), 根级fcc_*.dll→插件;
        // 不复制不链接, 绝对路径注册进 config, 本地文件不动)
        std::string dir = args.value("dir", "");
        if (dir.empty()) {
            out["error"] = "market.add_local: missing 'dir'";
            return true;
        }
        LocalPkgResult r = addLocalPkgDir(dir);
        out["ok"] = r.ok;
        out["kind"] = r.kind;
        out["pkg"] = r.pkg;
        if (!r.ok) out["error"] = r.error;
        nlohmann::json arr = nlohmann::json::array();
        for (auto& d : localPkgDirs("extension")) arr.push_back(d);
        out["dirs"] = std::move(arr);
        return true;
    }
    if (!strcmp(op, "remove_local")) {
        // 移除本地目录注册(设置页本地行[取消]同源; 本地文件不动;
        // 扩展附带运行期清场: 回调卸载+fpk卸载)
        std::string dir = args.value("dir", "");
        if (dir.empty()) {
            out["error"] = "market.remove_local: missing 'dir'";
            return true;
        }
        LocalPkgResult r = removeLocalPkgDir(dir);
        out["ok"] = r.ok;
        out["kind"] = r.kind;
        out["pkg"] = r.pkg;
        if (!r.ok) out["error"] = r.error;
        return true;
    }
    if (!strcmp(op, "list_local")) {
        // 已注册本地目录清单(kind=extension(默认)|plugin)
        std::string kind = args.value("kind", "extension");
        nlohmann::json arr = nlohmann::json::array();
        for (auto& d : localPkgDirs(kind)) arr.push_back(d);
        out[kind == "plugin" ? "plugins" : "extensions"] = std::move(arr);
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "status")) {
        market::SearchSnap ss = market::searchSnap();
        market::DlSnap ds = market::dlSnap();
        market::RmSnap rs = market::removeSnap();
        const char* stName;
        switch (ss.st) {
        case market::SearchSt::Searching: stName = "searching"; break;
        case market::SearchSt::Done: stName = "done"; break;
        case market::SearchSt::Failed: stName = "failed"; break;
        default: stName = "idle"; break;
        }
        out["search"]["state"] = stName;
        out["search"]["error"] = ss.error;
        out["search"]["count"] = (int)ss.repos.size();
        if (ss.st == market::SearchSt::Done) {
            nlohmann::json arr = nlohmann::json::array();
            for (auto& r : ss.repos) {
                arr.push_back({{"full_name", r.fullName},
                               {"stars", r.stars},
                               {"branch", r.branch},
                               {"description", r.description},
                               // 付费声明(搜索后并发拉 raw 清单; 失败=免费显示)
                               {"decl_fetched", r.declFetched},
                               {"paid", r.paid},
                               {"price", r.price},
                               {"trial_days", r.trialDays},
                               {"pay_url", r.payUrl},
                               {"pay_id", r.payId}});
            }
            out["search"]["repos"] = std::move(arr);
        }
        const char* dlName;
        switch (ds.st) {
        case market::DlSt::Working: dlName = "working"; break;
        case market::DlSt::Done: dlName = "done"; break;
        case market::DlSt::Failed: dlName = "failed"; break;
        case market::DlSt::Cancelled: dlName = "cancelled"; break;
        default: dlName = "idle"; break;
        }
        out["download"]["state"] = dlName;
        // working 子阶段: fetching(仓库元信息API) / downloading(拉zip) /
        // installing(解压落盘)
        const char* phName = "downloading";
        switch (ds.phase) {
        case market::DlPhase::FetchingMeta: phName = "fetching"; break;
        case market::DlPhase::Installing: phName = "installing"; break;
        default: break;
        }
        out["download"]["phase"] = phName;
        out["download"]["task"] = ds.task;
        out["download"]["repo"] = ds.repo;
        out["download"]["message"] = ds.message;
        out["download"]["pending_restart"] = ds.pendingRestart;
        out["download"]["got"] = ds.got;    // Downloading 已收字节(进度)
        out["download"]["total"] = ds.total; // 总字节(0=未知/chunked)
        const char* rmName;
        switch (rs.st) {
        case market::RmSt::Working: rmName = "working"; break;
        case market::RmSt::Done: rmName = "done"; break;
        case market::RmSt::Failed: rmName = "failed"; break;
        default: rmName = "idle"; break;
        }
        out["remove"]["state"] = rmName;
        out["remove"]["kind"] =
            rs.kind == market::RmKind::Extension ? "extension" : "plugin";
        out["remove"]["name"] = rs.name;
        out["remove"]["message"] = rs.message;
        // 待更新包(扩展页行尾[更新]同源; 扩展页打开时后台检测命中项)
        nlohmann::json uarr = nlohmann::json::array();
        for (auto& u : market::updatesSnap())
            uarr.push_back({{"pkg", u.pkg}, {"repo", u.repo}});
        out["updates"] = std::move(uarr);
        return true;
    }
    (void)args;
    out["error"] = std::string("market: unknown op '") + op + "'";
    return true;
}

// ---- extpay 域 — 插件/扩展单独付费(独立于主体付费通道; ext_pay) ----
// 记录/查询 fcc 注册表付费信息 + 付费声明登记 + 付费对话框弹出。
// 插件(Lua fcc.pay.*)与 C++ 插件(host->fcc_rpc)与 debug-server 同源。
static bool rpcExtPay(const char* op, const nlohmann::json& args,
                      nlohmann::json& out) {
    auto jInfo = [&](const extpay::Info& in) {
        nlohmann::json j;
        j["has"] = in.has;
        j["paid"] = in.paid;
        j["trial_start"] = in.trialStartFt;
        j["trial_days"] = in.trialDays;
        j["paid_at"] = in.paidAtFt;
        j["trial_left"] = extpay::trialLeftDays(in);
        j["expired"] = extpay::trialExpired(in);
        if (!in.data.empty()) j["data"] = in.data;
        return j;
    };
    if (!strcmp(op, "help")) {
        out["domain"] = "extpay";
        out["ops"] = {"query", "record", "begin_trial", "dialog", "decl", "list"};
        out["note"] = "插件/扩展单独付费(记录在 fcc 注册表; 支付由插件作者自管)";
        return true;
    }
    if (!strcmp(op, "query")) {
        std::string id = args.value("id", "");
        if (id.empty()) {
            out["error"] = "extpay.query: missing 'id'";
            return true;
        }
        out = jInfo(extpay::query(id));
        return true;
    }
    if (!strcmp(op, "record")) {
        // 插件验证用户付费凭证后调用: 记录已付费(data=凭证串, 可空)
        std::string id = args.value("id", "");
        if (id.empty()) {
            out["error"] = "extpay.record: missing 'id'";
            return true;
        }
        std::string data = args.value("data", "");
        out["ok"] = extpay::record(id, data);
        out["info"] = jInfo(extpay::query(id));
        return true;
    }
    if (!strcmp(op, "begin_trial")) {
        // 开始试用(幂等; days<30 保底30 — 收费必须提供1个月试用)
        std::string id = args.value("id", "");
        if (id.empty()) {
            out["error"] = "extpay.begin_trial: missing 'id'";
            return true;
        }
        int days = args.value("days", 30);
        out["ok"] = extpay::beginTrial(id, days);
        out["info"] = jInfo(extpay::query(id));
        return true;
    }
    if (!strcmp(op, "dialog")) {
        std::string id = args.value("id", "");
        if (id.empty()) {
            out["error"] = "extpay.dialog: missing 'id'";
            return true;
        }
        extpay::requestDialog(id);
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "decl")) {
        // 登记付费声明(内存表; 插件自声明/搜索拉取共用)
        std::string id = args.value("id", "");
        if (id.empty()) {
            out["error"] = "extpay.decl: missing 'id'";
            return true;
        }
        extpay::Decl d;
        d.paid = args.value("paid", false);
        d.price = args.value("price", "");
        d.trialDays = args.value("trial_days", 30);
        d.payUrl = args.value("pay_url", "");
        d.payDesc = args.value("pay_desc", "");
        d.name = args.value("name", "");
        extpay::setDecl(id, d);
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "list")) {
        // 列出已声明 id 的付费状态(fcc 注册表逐条查询)
        nlohmann::json arr = nlohmann::json::array();
        for (auto& id : extpay::declaredIds()) {
            nlohmann::json it;
            it["id"] = id;
            extpay::Decl d;
            if (extpay::getDecl(id, d)) {
                it["decl"] = {{"paid", d.paid},
                              {"price", d.price},
                              {"trial_days", d.trialDays},
                              {"pay_url", d.payUrl},
                              {"name", d.name}};
            }
            it["info"] = jInfo(extpay::query(id));
            arr.push_back(std::move(it));
        }
        out["items"] = std::move(arr);
        return true;
    }
    out["error"] = std::string("extpay: unknown op '") + op + "'";
    return true;
}

// ---- paysite 域 — fcc.zyfun.com 站点订单上传/查询（#2625; 后台设施） ----
// ops: help / id / upload / query
// 注意: 网络调用为同步阻塞（net::），仅限 worker 线程域（debug-server/Lua 工作线程）；
//       单机上传/查询各 2 次/日（本地计数+服务器配额双防），超限回 quota_hit=true。
static bool rpcPaySite(const char* op, const nlohmann::json& args,
                       nlohmann::json& out) {
    if (!strcmp(op, "help")) {
        out["domain"] = "paysite";
        out["ops"] = {"id", "url", "upload", "query"};
        out["note"] = "fcc.zyfun.com 订单上传/查询; 上传/查询各2次/日(设备配额)";
        return true;
    }
    if (!strcmp(op, "id")) {
        out["device_id"] = pay::site::deviceId();
        return true;
    }
    if (!strcmp(op, "url")) {
        // 官网访问 URL(附带单向散列设备标识令牌; 风主令#12400) — 设置关于页同源
        out["url"] = pay::site::visitUrl();
        return true;
    }
    if (!strcmp(op, "upload")) {
        auto r = pay::site::uploadSettled();
        out["ok"] = r.ok;
        out["quota_hit"] = r.quotaHit;
        out["accepted"] = r.accepted;
        out["total"] = r.total;
        return true;
    }
    if (!strcmp(op, "query")) {
        auto r = pay::site::queryOrders();
        out["ok"] = r.ok;
        out["quota_hit"] = r.quotaHit;
        out["count"] = r.count;
        out["paid_at"] = r.paidAt;
        return true;
    }
    out["error"] = std::string("paysite: unknown op '") + op + "'";
    return true;
}

// ---- log 域 — 统一日志查询/搜索(log.cpp环形缓冲+文件) ----
// info{}/tail{n}/read{from,n}/search{q,limit,from_end}/clear{}
static bool rpcLog(const char* op, const nlohmann::json& args,
                   nlohmann::json& out) {
    if (!strcmp(op, "info")) {
        LogInfo info = logQueryInfo();
        out["enabled"] = info.enabled;
        out["path"] = info.path;
        out["fileBytes"] = info.fileBytes;
        out["fileLines"] = info.fileLines;
        out["sessionFirstFileLine"] = info.sessionFirstFileLine;
        out["sessionLines"] = info.sessionLines;
        out["ringDropped"] = info.ringDropped;
        out["maxBytes"] = 512LL * 1024 * 1024;
        return true;
    }
    if (!strcmp(op, "tail")) {
        int n = args.value("n", 50);
        if (n <= 0 || n > 5000) n = 50;
        auto lines = logTailLines(n);
        LogInfo info = logQueryInfo();
        nlohmann::json arr = nlohmann::json::array();
        for (auto& [seq, text] : lines)
            arr.push_back({{"seq", seq},
                           {"fileLine", info.sessionFirstFileLine + seq - 1},
                           {"text", text}});
        out["lines"] = std::move(arr);
        out["count"] = (int)lines.size();
        return true;
    }
    if (!strcmp(op, "read")) {
        long long from = args.value("from", 1);
        int n = args.value("n", 100);
        if (from < 1) from = 1;
        if (n <= 0 || n > 5000) n = 100;
        auto lines = logReadLines(from, n);
        nlohmann::json arr = nlohmann::json::array();
        for (auto& [line, text] : lines)
            arr.push_back({{"line", line}, {"text", text}});
        out["lines"] = std::move(arr);
        out["count"] = (int)lines.size();
        out["from"] = from;
        return true;
    }
    if (!strcmp(op, "search")) {
        std::string q = args.value("q", "");
        if (q.empty()) { out["error"] = "log.search: missing 'q'"; return true; }
        int limit = args.value("limit", 100);
        bool fromEnd = args.value("from_end", true);
        if (limit <= 0 || limit > 5000) limit = 100;
        auto lines = logSearchLines(q, limit, fromEnd);
        nlohmann::json arr = nlohmann::json::array();
        for (auto& [line, text] : lines)
            arr.push_back({{"line", line}, {"text", text}});
        out["q"] = q;
        out["matches"] = std::move(arr);
        out["count"] = (int)lines.size();
        return true;
    }
    if (!strcmp(op, "clear")) {
        out["ok"] = logClearAll();
        return true;
    }
    out["error"] = std::string("log: unknown op '") + op + "'";
    return true;
}

// ---- debug 域 — debug-server 运行控制(F5热键同语义, 远程/自动化) ----
static bool rpcDebug(const char* op, const nlohmann::json& args,
                     nlohmann::json& out) {
    if (!strcmp(op, "status")) {
        out["running"] = debugServerRunning();
        out["port"] = Env::instance().debugServerPort;
        return true;
    }
    if (!strcmp(op, "stop")) {
        bool was = debugServerRunning();
        if (was) {
            debugServerStop();
            LOGI("[debug] rpc debug.stop\n");
        }
        out["ok"] = true;
        out["was"] = was;
        out["running"] = debugServerRunning();
        return true;
    }
    if (!strcmp(op, "start")) {
        if (debugServerRunning()) {
            out["ok"] = true;
            out["port"] = Env::instance().debugServerPort;
            out["note"] = "already running";
            return true;
        }
        setDebugEnabled(true);   // debug-server=调试模式 → 日志文件同步开启
        int want = args.value("port", 0);
        if (want <= 0)
            want = Env::instance().debugServerPort > 0
                       ? Env::instance().debugServerPort : 8620;
        int got = debugServerStart(want);
        if (got > 0) {
            Env::instance().debugServerPort = got;
            out["ok"] = true;
            out["port"] = got;
            out["url"] = "http://127.0.0.1:" + std::to_string(got);
        } else {
            out["error"] = "debug.start: bind failed (ports occupied?)";
        }
        return true;
    }
    if (!strcmp(op, "assoc_list")) {
        // 设置页"文件关联"列表实际数据(与渲染完全同源快照) — 运行期真实状态
        nlohmann::json groups = nlohmann::json::array();
        for (const auto& g : settingsAssocListForDebug()) {
            nlohmann::json jg;
            jg["group"] = g.group;
            jg["fromPlugin"] = g.fromPlugin;
            jg["exts"] = g.exts;
            groups.push_back(jg);
        }
        out["groups"] = groups;
        out["plugins_scanned"] = PluginHost::instance().pluginsScanned();
        out["registered_version"] =
            (uint64_t)PluginHost::instance().registeredExtensionsVersion();
        return true;
    }
    (void)args;
    out["error"] = std::string("debug: unknown op '") + op + "'";
    return true;
}

// ---- hotreload 域 — 热重载/Shader编译状态查询 (#2077) ----
static bool rpcHotreload(const char* op, const nlohmann::json& args,
                         nlohmann::json& out) {
    if (!strcmp(op, "status")) {
        // 线程/进行中周期/最近完成/Shader缓存统计(命中/编译/失败/最后错误)
        hotreload::Status st = hotreload::status();
        out["watcher_live"] = st.watcherLive;
        out["gl_thread_live"] = st.glThreadLive;
        out["in_flight"] = st.inFlight;
        out["last"] = {{"label", st.lastLabel}, {"ok", st.lastOk},
                       {"done_at", st.lastDoneAt}};
        out["shader"] = {{"hits", st.shaderHits}, {"misses", st.shaderMisses},
                         {"errors", st.shaderErrors},
                         {"last_error", st.lastShaderError}};
        return true;
    }
    (void)args;
    out["error"] = std::string("hotreload: unknown op '") + op + "'";
    return true;
}

// ---- plugin 域 — 插件枚举 + 插件注册RPC域的发现/调用 (#9647) ----
// 数据源: PluginHost 已加载插件表 + v37 多插件RPC域注册表(v34单桥兼容)。
static const char* pluginCategoryName(int cat) {
    switch (cat) {
        case 1: return "video";
        case 2: return "image_processing";
        case 3: return "ui";
        case 4: return "input";
        case 5: return "softbody";
        case 6: return "renderer";
        case 7: return "script";
        case 8: return "file_format";
        case 9: return "audio";
        case 10: return "physics";
        case 99: return "custom";
        default: return "unknown";
    }
}

static bool rpcPlugin(const char* op, const nlohmann::json& args,
                      nlohmann::json& out) {
    // 枚举全部已加载插件(name/category/version/dll/初始化状态)
    if (!strcmp(op, "list")) {
        // (refine3#5) 锁内快照: RPC 线程与插件扫描线程并发 push 安全
        const auto plugins = PluginHost::instance().pluginsSnapshot();
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& p : plugins) {
            nlohmann::json j;
            j["name"] = p.name;
            j["description"] = p.description;
            j["category"] = pluginCategoryName((int)p.category);
            j["category_id"] = (int)p.category;
            j["version"] = p.api ? (int)p.api->version : 0;
            j["initialized"] = p.initialized;
            // dllPath → 文件名(路径含部署目录信息, 枚举输出只留dll名)
            const char* base = p.dllPath.c_str();
            if (const char* s1 = strrchr(base, '\\')) base = s1 + 1;
            if (const char* s2 = strrchr(base, '/')) base = s2 + 1;
            j["dll"] = base;
            arr.push_back(std::move(j));
        }
        out["plugins"] = std::move(arr);
        out["count"] = (int)plugins.size();
        out["scanned"] = PluginHost::instance().pluginsScanned();
        return true;
    }
    // 枚举插件注册的扩展RPC域(含注册插件名) — "从插件获取API"的自发现入口
    if (!strcmp(op, "rpc_domains")) {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& reg : PluginHost::extRpcDomainRegs()) {
            if (reg.domainsCsv.empty()) continue;
            // csv展开为逐域条目
            const char* p = reg.domainsCsv.c_str();
            while (p && *p) {
                const char* comma = strchr(p, ',');
                std::string dom(p, comma ? (size_t)(comma - p) : strlen(p));
                if (!dom.empty())
                    arr.push_back({{"domain", dom}, {"plugin", reg.pluginName}});
                p = comma ? comma + 1 : nullptr;
            }
        }
        // v34 单桥兼容条目(未升级v37的注册方; 现行lua插件v37+已带域名)
        if (auto legacy = PluginHost::extRpcBridge())
            arr.push_back({{"domain", "*"}, {"plugin", "(v34 bridge)"}});
        out["domains"] = std::move(arr);
        out["count"] = out["domains"].size();
        return true;
    }
    // 定向调用插件注册的RPC域API: {domain, op, args?}
    // 与 fccRpcDispatch("<domain>",...) 的区别: 只查插件注册表(不落内建域),
    // 语义=显式"调用插件API"; 未注册域明确报错。
    if (!strcmp(op, "call")) {
        std::string domain = args.value("domain", "");
        std::string subOp = args.value("op", "");
        if (domain.empty() || subOp.empty()) {
            out["error"] = "call: domain/op required";
            return true;
        }
        std::string pluginName;
        auto bridge = PluginHost::findExtRpcDomainBridge(domain.c_str(),
                                                         &pluginName);
        if (!bridge) {
            out["error"] = "call: domain '" + domain +
                           "' not registered by any plugin "
                           "(see plugin.rpc_domains)";
            return true;
        }
        std::string argsJson = "{}";
        if (args.contains("args")) argsJson = args["args"].dump();
        const char* r = bridge(domain.c_str(), subOp.c_str(),
                               argsJson.c_str());
        if (!r || !*r) {
            out["error"] = "call: plugin '" + pluginName +
                           "' returned no result for op '" + subOp + "'";
            return true;
        }
        nlohmann::json parsed = nlohmann::json::parse(r, nullptr, false);
        if (parsed.is_discarded()) {
            out["error"] = "call: invalid JSON from plugin bridge";
            out["raw"] = r;
            return true;
        }
        out = std::move(parsed);   // 插件结果原样透传
        return true;
    }
    (void)args;
    out["error"] = std::string("plugin: unknown op '") + op + "'";
    return true;
}

// ---- ocean 域 — 海洋调试 (#2218 风主令): grid线框切换 + grid数据导出 ----
namespace {

// WRAP 双线性采样 RGBA 浮点场 (z外层: slice*N*N*4) — 与 VS sampWLin 同语义
void oceanSample4(const float* f, int N, float u, float v, float* o) {
    u -= floorf(u); v -= floorf(v);
    float x = u * N, y = v * N;
    int x0 = (int)floorf(x), y0 = (int)floorf(y);
    float fx = x - x0, fy = y - y0;
    int x1 = (x0 + 1) % N, y1 = (y0 + 1) % N;
    x0 %= N; y0 %= N;
    auto at = [&](int yy, int xx, int c) {
        return f[((size_t)yy * N + xx) * 4 + c];
    };
    for (int c = 0; c < 4; ++c) {
        o[c] = (at(y0, x0, c) * (1 - fx) + at(y0, x1, c) * fx) * (1 - fy)
             + (at(y1, x0, c) * (1 - fx) + at(y1, x1, c) * fx) * fy;
    }
}

float oceanChoppyGain(float ch) {   // 同 ocean_shared/vs_ocean_grid choppy 映射
    float g = (ch < 1.0f) ? (0.4f + (std::max)(ch, 0.0f) * 2.0f)
                          : (2.4f + ((std::min)(ch, 2.0f) - 1.0f) * 0.8f);
    return g * 0.669f;
}

// PGM(P5, 8bit) 便于目检; 写入失败返回 false
bool oceanWritePgm(const std::string& path, int N, const std::vector<uint8_t>& px) {
    std::ofstream f(path.c_str(), std::ios::binary);
    if (!f) return false;
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "P5\n%d %d\n255\n", N, N);
    f.write(hdr, (std::streamsize)strlen(hdr));
    f.write((const char*)px.data(), (std::streamsize)px.size());
    return (bool)f;
}

} // namespace

// airwave 域: 声浪事件(节律/大音量重低音)与驱散开关 — 无UI, 仅RPC控制
//   disperse {on?}  大音量重低音对 昆虫/飞鸟/鱼群 的驱散效果开关; 缺省 on=切换
//   info            声浪事件实时状态(脉冲/事件序号/声浪力度方向/偏航/起音诊断)
//   events {n?}     最近触发的事件记录(墙钟时刻/类型/强度/响度) — 实测核对音乐节律
static bool rpcAirwave(const char* op, const nlohmann::json& args,
                       nlohmann::json& out) {
    if (!strcmp(op, "disperse")) {
        bool ok = fcc::mainThreadSync<bool>([&args] {
            bool on = args.contains("on") ? args.value("on", false)
                                          : !g_config.airwaveDisperse;
            g_config.airwaveDisperse = on;
            airwave::g_airwave.setDisperseEnabled(on);
            return true;
        }, false);
        out["ok"] = ok;
        out["disperse"] = g_config.airwaveDisperse;
        return true;
    }
    if (!strcmp(op, "info")) {
        auto st = airwave::g_airwave.getSoundEventStats();
        out["ok"] = true;
        out["rhythmPulse"] = airwave::g_airwave.getRhythmPulse();
        out["dispersePulse"] = airwave::g_airwave.getDispersePulse();
        out["rhythmIdx"] = airwave::g_airwave.getRhythmEventIdx();
        out["disperseIdx"] = airwave::g_airwave.getDisperseEventIdx();
        out["turnX"] = airwave::g_airwave.getTurnDirX();
        out["turnY"] = airwave::g_airwave.getTurnDirY();
        out["turnZ"] = airwave::g_airwave.getTurnDirZ();
        out["turnHold"] = airwave::g_airwave.getTurnHold();
        out["rhythmLive"] = airwave::g_airwave.getRhythmLive();
        out["dirX"] = airwave::g_airwave.getForceDirX();
        out["dirZ"] = airwave::g_airwave.getForceDirZ();
        out["disperseEnabled"] = st.disperseEnabled;
        out["rhythmCount"] = st.rhythmCount;
        out["disperseCount"] = st.disperseCount;
        out["onsetCount"] = st.onsetCount;
        out["flux"] = st.flux;
        out["thresh"] = st.thresh;
        out["period"] = st.period;      // 拍周期秒(节拍跟踪)
        out["bpm"] = st.bpm;
        out["beatCount"] = st.beatCount;
        out["lastBeatT"] = st.lastBeatT;
        out["beatOnset"] = st.beatOnset;
        out["beatThresh"] = st.beatThresh;
        out["bass"] = st.bass;
        out["loud"] = st.loud;
        out["enabled"] = airwave::g_airwave.isEnabled();
        out["sysMode"] = airwave::g_airwave.isSystemMode();
        out["capReady"] = airwave::g_airwave.isSystemAudioReady();
        return true;
    }
    if (!strcmp(op, "events")) {
        std::vector<airwave::AirWaveSystem::SoundEventRec> recs;
        airwave::g_airwave.getSoundEvents(recs);
        int n = args.value("n", (int)recs.size());
        if (n < 0) n = 0;
        if (n > (int)recs.size()) n = (int)recs.size();
        nlohmann::json arr = nlohmann::json::array();
        for (size_t i = recs.size() - (size_t)n; i < recs.size(); i++) {
            arr.push_back({{"t", recs[i].t}, {"type", recs[i].type},
                           {"strength", recs[i].strength}, {"loud", recs[i].loud}});
        }
        out["ok"] = true;
        out["total"] = airwave::g_airwave.getRhythmEventIdx()
                     + airwave::g_airwave.getDisperseEventIdx();
        out["events"] = arr;
        return true;
    }
    return false;
}

// #2527 涟漪注入链路统计 (永久诊断: 实际触发的水波数量/速率/池状态)
static bool rpcRipples(const char* op, const nlohmann::json& args,
                       nlohmann::json& out) {
    // #2532 inject=诊断注入选手落点 (自动化验收/无鼠标环境复现; 主线程执行
    // — s_pendingDrops 非线程安全): {u,v}=图片UV精确落点(缺省0.5,0.5),
    // {count}=次数(默认1), {radiusPx}=屏幕像素半径(默认40=鼠标click同级),
    // {strength}=强度(默认0.14=click), {sound}=声场准入标记, {move}=move语义
    // (4Hz离散+批注入, 与鼠标划水同链)。注入需要 frame() 活跃 (水面mask/
    // 水波emitter/海洋), 否则仅入队不消费 — 由 stats.try/pass 可观测。
    if (!strcmp(op, "inject")) {
        float u = args.value("u", 0.5f);
        float v = args.value("v", 0.5f);
        int count = args.value("count", 1);
        float radiusPx = args.value("radiusPx", 40.0f);
        float strength = args.value("strength", 0.14f);
        bool sound = args.value("sound", false);
        if (count < 1) count = 1;
        if (count > 32) count = 32;
        bool ok = fcc::mainThreadSync<bool>(
            [u, v, count, radiusPx, strength, sound] {
                for (int i = 0; i < count; i++)
                    dx11ripples::injectDropAt(u, v, radiusPx, strength, false, sound);
                return true;
            },
            false);
        out["ok"] = ok;
        out["injected"] = ok ? count : 0;
        return true;
    }
    if (strcmp(op, "stats")) return false;
    dx11ripples::RippleStats st = dx11ripples::getRippleStats();
    out["ok"] = true;
    out["total"] = {
        {"try", st.tryTotal}, {"pass", st.passTotal},
        {"envFull", st.envFullTotal}, {"poolFull", st.poolFullTotal},
        {"oceanRej", st.oceanRejTotal}, {"injQ", st.injQTotal},
        {"maskDrop", st.maskDropTotal}};
    out["rate"] = {   // 自上次调用以来的窗口速率 (连调两次差分=实时)
        {"windowSec", st.windowSec},
        {"tryPerSec", st.tryPerSec}, {"passPerSec", st.passPerSec},
        {"injQPerSec", st.injQPerSec}};
    out["pool"] = {   // 低特效门控池 (48环境+12交互预留)
        {"poolN", st.poolN}, {"envN", st.envN},
        {"interactN", st.interactN}, {"pendN", st.pendN}};
    out["state"] = {
        {"lowMode", st.lowMode}, {"res", st.res},
        {"renderSuppressed", st.renderSuppressed}};
    return true;
}

// #2730 sky 域: 云轨迹交互 E2E 笔迹注入 (不动真实键鼠) + 状态取证。
// cloud_trail_path {u,v}=图片UV笔迹点, {frames}=覆盖帧数; cloud_trail_mouse
// {x,y}=DX px; cloud_trail_info → brush/生效幅/场开关/本帧stamp数 + 交互场
// 基准参数 (#2851 trailRefH=常量2000m 视线投影参考面, horizonV, fovV)。
static bool rpcSky(const char* op, const nlohmann::json& args,
                   nlohmann::json& out) {
    if (!strcmp(op, "cloud_trail_path")) {
        float u = args.value("u", 0.5f);
        float v = args.value("v", 0.5f);
        int frames = args.value("frames", 2);
        dx11sky::cloudTrailPathPoint(u, v, frames);
        out["ok"] = true;
        out["u"] = u; out["v"] = v; out["frames"] = frames;
        return true;
    }
    if (!strcmp(op, "cloud_trail_mouse")) {
        float x = args.value("x", 0.0f);
        float y = args.value("y", 0.0f);
        int frames = args.value("frames", 1);
        dx11sky::cloudTrailMouseOverride(x, y, frames);
        out["ok"] = true; out["frames"] = frames;
        return true;
    }
    // #2765 诊断: 场回读统计 (带面积/R幅/生成年龄 + CPU侧消散系数k) —
    // 判定 cloudEvolve=0 时场是否仍在衰减 (主线程: GPU staging 回读)
    if (!strcmp(op, "cloud_trail_stats")) {
        auto j = fcc::mainThreadSync<std::string>(
            [] { return dx11sky::cloudTrailFieldStats(); }, std::string());
        out["stats"] = nlohmann::json::parse(j, nullptr, false);
        out["ok"] = true;
        return true;
    }
    // (#2865) dome/trail 状态诊断 (只读, 验收取证): 合成门控/裁剪开关/裁剪盒/
    // 场域/块进度/命中块位图/crossfade 分母/场能量
    if (!strcmp(op, "cloud_diag")) {
        auto d = fcc::mainThreadSync<dx11sky::CloudDiag>(
            [] { return dx11sky::cloudDiag(); }, dx11sky::CloudDiag{});
        out["ok"] = true;
        out["cloudOn"] = d.cloudOn;
        out["clipOn"] = d.clipOn;
        out["box"] = {d.box[0], d.box[1], d.box[2], d.box[3]};
        out["aabbMin"] = {d.aabbMin[0], d.aabbMin[1]};
        out["aabbMax"] = {d.aabbMax[0], d.aabbMax[1]};
        out["domeBlock"] = d.domeBlock;
        out["blocksThisFrame"] = d.blocksThisFrame;
        out["dirtyPop"] = d.dirtyPop;
        out["donePop"] = d.donePop;
        out["showEmpty"] = d.showEmpty;
        out["prevEmpty"] = d.prevEmpty;
        out["liveDirty"] = d.liveDirty;
        out["domeFull"] = d.domeFull;
        out["domeReady"] = d.domeReady;
        out["ageShow"] = d.ageShow;
        out["agePrev"] = d.agePrev;
        out["cycleDur"] = d.cycleDur;
        out["blendDur"] = d.blendDur;
        out["trailEnergy"] = d.trailEnergy;
        // (#3139) 坐标链取证: 回查连续性数值分析 (风·kCloudAdvectK 口径)
        out["timeSec"] = d.timeSec;
        out["showT"] = d.showT;
        out["prevT"] = d.prevT;
        out["swapT"] = d.swapT;
        out["blend"] = d.blend;
        out["showWind"] = {d.showWind[0], d.showWind[1]};
        out["prevWind"] = {d.prevWind[0], d.prevWind[1]};
        out["realWind"] = {d.realWind[0], d.realWind[1]};
        out["showAltMid"] = d.showAltMid;
        // (#3139) 预算/节奏仪表: 块价标定/预算/计划块数/名义周期/轮换块进度/gate扣帧
        out["blkCalMs"] = d.blkCalMs;
        out["marchBudget"] = d.marchBudget;
        out["blocksPerFrame"] = d.blocksPerFrame;
        out["cycTgt"] = d.cycTgt;
        out["swapBlock"] = d.swapBlock;
        out["gateHold"] = d.gateHold;
        // (#3139) 拉伸/回退数值检测: 视在角速度(deg/s, θ=5/15/30/45/60/85°)、
        // 剪切比、锚点误差(代数相消应≈0)、周期形态差 dzEst
        out["omega"] = {d.omega[0], d.omega[1], d.omega[2],
                        d.omega[3], d.omega[4], d.omega[5]};
        out["shearRatio"] = d.shearRatio;
        out["anchorErrShow"] = d.anchorErrShow;
        out["anchorErrPrev"] = d.anchorErrPrev;
        out["evolve"] = d.evolve;
        out["dzEst"] = d.dzEst;
        return true;
    }
    // (#3139九轮b 风主令#15918) 云层渲染坐标探针: dome show 探针域读回 +
    // CPU 复刻 ps_sky 决策链 (cduv/采样内容, #3193 锚=常量中面) — RPC 轮询
    // 序列分析轮换跳变在渲染坐标/内容上的暴露 (像素差分判据被否决)。
    if (!strcmp(op, "cloud_probe")) {
        auto j = fcc::mainThreadSync<std::string>(
            [] { return std::string(dx11sky::cloudProbeJson()); }, std::string());
        out = nlohmann::json::parse(j, nullptr, false);
        return out.value("ok", false);
    }
    if (strcmp(op, "cloud_trail_info")) return false;
    const weather::Params& p = weather::params();
    const weather::State& st = weather::state();
    out["ok"] = true;
    out["brush"] = p.cloudMouseBrush;
    out["rodDev"] = dx11sky::cloudTrailRodDev();   // #2851 族别竖向发育量 (生成棍高度)
    out["trailOn"] = dx11sky::cloudTrailOn() > 0.5f;
    out["stampN"] = dx11sky::cloudTrailStampCount();
    out["trailRefH"] = 2000.0f;   // #2851 交互参考面 (常量标度, 与 shader 同值)
    out["cloudAltitude"] = p.cloudAltitude;
    out["cloudThickness"] = p.cloudThickness;
    out["horizonV"] = st.horizonV;
    out["fovV"] = p.fovVRad();
    out["coverage"] = p.cloudCoverage;
    out["coverageRatio"] = p.cloudCoverageRatio;   // #15896 真实面积比
    out["density"] = p.cloudDensity;
    // #2730 取证: 云交互门控链 (shouldRun=sky/ocean开关+线框激活; want=|brush|·sky)
    out["skyEnabled"] = p.skyEnabled;
    out["maskSky"] = fxcurvemask::active(fxcurvemask::Slot::Sky);
    out["shouldRun"] = dx11sky::shouldRun();
    out["rtOk"] = dx11sky::cloudTrailRtOk() > 0.5f;   // 场RT已建 (ensureTrailRT)
    out["psOk"] = dx11sky::cloudTrailPsOk() > 0.5f;   // ps_cloud_trail 已编译
    return true;
}

static bool rpcOcean(const char* op, const nlohmann::json& args,
                     nlohmann::json& out) {
    // ① 切换海洋 grid 线框叠加 ({on?=toggle} — 与海洋面板 mesh线框同字段)
    if (!strcmp(op, "wireframe")) {
        bool was = weather::params().oceanWireframe;
        bool on = args.contains("on") ? args["on"].get<bool>() : !was;
        weather::mutateParams([on](weather::Params& p) { p.oceanWireframe = on; });
        out["ok"] = true;
        out["was"] = was;
        out["on"] = weather::params().oceanWireframe;
        return true;
    }
    // ①b 海洋水流UV动画开关 ({on?=toggle}; #3499: 节能档 FFT/timeSec 冻结下仅泡沫/细节波链抽帧平流)
    if (!strcmp(op, "flow_anim")) {
        bool was = weather::params().oceanFlowAnim;
        bool on = args.contains("on") ? args["on"].get<bool>() : !was;
        weather::mutateParams([on](weather::Params& p) { p.oceanFlowAnim = on; });
        out["ok"] = true;
        out["was"] = was;
        out["on"] = weather::params().oceanFlowAnim;
        return true;
    }
    // ② 快照: 参数/派生/网格/级联状态 (无GPU回读)
    if (!strcmp(op, "info")) {
        const weather::Params& p = weather::params();
        const weather::State& st = weather::state();
        float wind = sqrtf(st.cloudWindX * st.cloudWindX +
                           st.cloudWindZ * st.cloudWindZ);
        float foX = 0.0f, foZ = 0.0f;
        dx11ocean::flowOffset(foX, foZ);   // #2218 r23.zw 积分偏移
        float cb108[108];
        dx11ocean::cbSnapshot(cb108);      // #2218 CB 真实字节直读
        out["ok"] = true;
        out["oceanEnabled"] = p.oceanEnabled;
        out["oceanWireframe"] = p.oceanWireframe;
        out["oceanFlowAnim"] = p.oceanFlowAnim;
        out["gridReady"] = dx11oceangrid::ready();
        out["oceanHorizon"] = dx11ocean::oceanHorizonV();
        {
            nlohmann::json cb = nlohmann::json::array();
            for (int i = 0; i < 108; ++i) cb.push_back(cb108[i]);
            out["cb108"] = std::move(cb);   // r0~r26 (432B, 行主序×4)
        }
        out["params"] = nlohmann::json::parse(
            weather::paramsToJsonString(p), nullptr, false);
        out["derived"] = {
            {"windSpeed", wind},
            {"cbWaveHeight", p.waveHeight * (0.55f + (std::min)(wind, 40.0f) / 34.0f)},
            {"waveLength", p.waveLength}, {"choppy", p.waveChoppy},
            {"choppyGain", oceanChoppyGain(p.waveChoppy)},
            {"timeSec", st.timeSec},
            {"flowX", sinf(p.flowDir * kPi / 180.0f) * p.flowSpeed},
            {"flowZ", cosf(p.flowDir * kPi / 180.0f) * p.flowSpeed},
            {"flowOffX", foX},   // #2218 r23.zw 积分偏移 (诊断同源)
            {"flowOffZ", foZ},
            {"camHeight", (std::max)(p.camHeight,
                                     weather::Params::kCamHeightMin)},
            {"camFovDeg", p.camFov}, {"fovVRad", p.fovVRad()},   // #2412
        };
        return true;
    }
    // ③ 导出海洋 grid 数据: FFT位移/法线图回读(raw+pgm) + 级联/网格参数 +
    //    CPU 复刻 VS 链按各环顶点密度采样的诊断统计(软钳触发/阈值带/翻折率)。
    //    {dir?=输出目录(缺省%TEMP%\fcc_ocean_grid), raw?=true, sample?=true}
    if (!strcmp(op, "grid_export")) {
        bool wantRaw = args.value("raw", true);
        bool wantSample = args.value("sample", true);
        std::string dir = args.value("dir", "");
        char defDir[MAX_PATH];
        GetTempPathA(MAX_PATH, defDir);
        if (dir.empty()) dir = std::string(defDir) + "fcc_ocean_grid";
        CreateDirectoryA(dir.c_str(), nullptr);
        // 主线程执行: D3D 回读 + CPU 采样 (weather/state 只读快照)
        auto job = [dir, wantRaw, wantSample]() -> nlohmann::json {
            nlohmann::json j;
            j["dir"] = dir;
            const weather::Params& p = weather::params();
            const weather::State& st = weather::state();
            int N = dx11oceanfft::debugMapSize();
            int C = dx11oceanfft::debugCascadeCount();
            j["fft"] = {{"mapSize", N}, {"cascades", C},
                        {"depth", dx11oceanfft::debugDepth()},
                        {"ready", dx11oceanfft::ready()}};
            j["gridReady"] = dx11oceangrid::ready();
            j["oceanHorizon"] = dx11ocean::oceanHorizonV();
            // ── 级联参数 ──
            nlohmann::json cas = nlohmann::json::array();
            for (int c = 0; c < C; ++c) {
                dx11oceanfft::CascadeDebug cd;
                dx11oceanfft::cascadeDebug(c, cd);
                cas.push_back({
                    {"tile", cd.tile}, {"windSpeed", cd.windSpeed},
                    {"angle", cd.angle}, {"alpha", cd.alpha}, {"wp", cd.wp},
                    {"whitecap", cd.whitecap}, {"foamAmount", cd.foamAmount},
                    {"dispScale", cd.dispScale}, {"normScale", cd.normScale},
                    {"time", cd.time}, {"acc", cd.acc}, {"dirty", cd.dirty},
                    {"uvScale", 1.0f / (std::max)(cd.tile, 1e-3f)}});
            }
            j["cascades"] = std::move(cas);
            // ── 天气/派生 (与 dx11_ocean.cpp CBOcean 填充同式) ──
            float wind = sqrtf(st.cloudWindX * st.cloudWindX +
                               st.cloudWindZ * st.cloudWindZ);
            // #2218: 与 dx11_ocean.cpp CBOcean 同式 — 波高已按 Hs=4σ=wh
            // 精确标定, CB 锚点=wh 本值 (旧风增益已删)
            float cbWaveHeight = p.waveHeight;
            float fdir = p.flowDir * kPi / 180.0f;
            float flowX = sinf(fdir) * p.flowSpeed;
            float flowZ = cosf(fdir) * p.flowSpeed;
            // #2218 采样域偏移 = r23.zw CPU 积分 (拖滑条连续; 旧 u·t
            // 乘法式瞬跳) — 与渲染链同源 (chainAt/分析脚本重建采样域用)
            float flowOffX = 0.0f, flowOffZ = 0.0f;
            dx11ocean::flowOffset(flowOffX, flowOffZ);
            float gGain = oceanChoppyGain(p.waveChoppy);
            // #2218 v5 (vs_ocean_grid.hlsl 同步): y×dispScale, xz×horizGain
            // (物理场) — 旧 knee/umax/gMax 钳制栈全删 (dx11_ocean.cpp r25)
            float gCap = 2.06f / (std::max)(0.55f + (std::min)(wind, 40.0f) / 34.0f, 1.0f);
            float hg0 = (std::min)(gGain, gCap);
            float hg1 = hg0 * 0.35f;
            j["params"] = nlohmann::json::parse(
                weather::paramsToJsonString(p), nullptr, false);
            j["derived"] = {
                {"windSpeed", wind}, {"cbWaveHeight", cbWaveHeight},
                {"choppyGain", gGain}, {"horizGain0", hg0},
                {"horizGain1", hg1},
                {"timeSec", st.timeSec}, {"flowX", flowX}, {"flowZ", flowZ},
                {"flowOffX", flowOffX}, {"flowOffZ", flowOffZ},
                {"camHeight", (std::max)(p.camHeight,
                                         weather::Params::kCamHeightMin)},
                {"camFovDeg", p.camFov}, {"fovVRad", p.fovVRad()}};
            // ── GPU 纹理回读 ──
            nlohmann::json jfiles = nlohmann::json::array();
            std::vector<float> dispF, normF;
            if (!dx11oceanfft::readbackFields(dispF, normF)) {
                j["error"] = "readback failed (fft not ready?)";
                return j;
            }
            // 纹理逐通道统计 + raw/PGM 落盘
            for (int c = 0; c < C; ++c) {
                const float* d = &dispF[(size_t)c * N * N * 4];
                const float* n = &normF[(size_t)c * N * N * 4];
                nlohmann::json chs = nlohmann::json::array();
                const char* dname[4] = {"hx", "hy", "hz", "w"};
                for (int ch = 0; ch < 4; ++ch) {
                    double mn = 1e30, mx = -1e30, ss = 0;
                    for (int i = 0; i < N * N; ++i) {
                        float v = d[(size_t)i * 4 + ch];
                        mn = (std::min)(mn, (double)v);
                        mx = (std::max)(mx, (double)v);
                        ss += (double)v * v;
                    }
                    chs.push_back({{"name", dname[ch]}, {"min", mn},
                                   {"max", mx},
                                   {"std", sqrt(ss / (double)(N * N))}});
                }
                j["dispStats"].push_back({{"cascade", c},
                                          {"channels", std::move(chs)}});
                if (wantRaw) {
                    char path[MAX_PATH];
                    snprintf(path, sizeof(path), "%s\\ocean_disp_c%d.f32",
                             dir.c_str(), c);
                    std::ofstream f(path, std::ios::binary);
                    f.write((const char*)d,
                            (std::streamsize)(sizeof(float) * N * N * 4));
                    if (f) jfiles.push_back(path);
                }
                {   // PGM 预览: hy 高度场 (±|max| 拉伸, 中灰=0)
                    std::vector<uint8_t> px((size_t)N * N);
                    float sc = 0.0f;
                    for (int i = 0; i < N * N; ++i)
                        sc = (std::max)(sc, fabsf(d[(size_t)i * 4 + 1]));
                    for (int i = 0; i < N * N; ++i) {
                        float v = d[(size_t)i * 4 + 1] / (sc > 1e-6f ? sc : 1);
                        px[i] = (uint8_t)((v * 0.5f + 0.5f) * 255.0f);
                    }
                    char path[MAX_PATH];
                    snprintf(path, sizeof(path), "%s\\ocean_disp_c%d_hy.pgm",
                             dir.c_str(), c);
                    if (oceanWritePgm(path, N, px)) jfiles.push_back(path);
                }
                if (wantRaw) {
                    char path[MAX_PATH];
                    snprintf(path, sizeof(path), "%s\\ocean_norm_c%d.f32",
                             dir.c_str(), c);
                    std::ofstream f(path, std::ios::binary);
                    f.write((const char*)n,
                            (std::streamsize)(sizeof(float) * N * N * 4));
                    if (f) jfiles.push_back(path);
                }
                // #2409 调试: 谱纹理落盘 (cur=modulate 实际采样 / tgt=目标)
                if (c == 0 && wantRaw) {
                    for (int wch = 0; wch < 2; ++wch) {
                        std::vector<float> spec;
                        if (dx11oceanfft::readbackSpectrumF32(wch, spec)) {
                            char spath[MAX_PATH];
                            snprintf(spath, sizeof(spath), "%s\\ocean_spec_%s_c0.f32",
                                     dir.c_str(), wch == 1 ? "tgt" : "cur");
                            std::ofstream sf(spath, std::ios::binary);
                            sf.write((const char*)spec.data(),
                                     (std::streamsize)(sizeof(float) * spec.size()));
                            if (sf) jfiles.push_back(spath);
                        }
                    }
                }
            }
            // ── CPU 复刻 vs_ocean_grid.hlsl 顶点链, 按环顶点密度采样诊断 ──
            // ⚠️ 与 vs_ocean_grid.hlsl 同步维护 (岸坡项缺距离场不建模)
            if (wantSample) {
                dx11oceangrid::MeshInfo mi = dx11oceangrid::meshInfo();
                j["mesh"] = {{"cell", {mi.cell[0], mi.cell[1], mi.cell[2]}},
                             {"half", {mi.half[0], mi.half[1], mi.half[2]}},
                             {"ringIndices",
                              {mi.ringIndices[0], mi.ringIndices[1],
                               mi.ringIndices[2]}},
                             {"vertCount", mi.vertCount},
                             {"idxCount", mi.idxCount},
                             {"meshMul", mi.meshMul},
                             {"meshReady", mi.meshReady}};
                struct RingStat {
                    const char* name;
                    float cell;
                    float x0, x1, z0, z1;
                };
                RingStat rings[3] = {
                    {"ring0", mi.cell[0], -64, 64, 4, 132},
                    {"ring1", mi.cell[1], -200, 200, 110, 510},
                    {"ring2", mi.cell[2], -320, 320, 420, 1220}};
                nlohmann::json rs = nlohmann::json::object();
                // flowOffX/Z 已在 derived 前取 dx11ocean::flowOffset (#2218)
                auto chainAt = [&](float wx, float wz, float& rawY,
                                   float& yOut, float& dx, float& dz,
                                   float& dm) {
                    float dv[3] = {0, 0, 0};     // raw 物理 (无 dispScale)
                    float out[3] = {0, 0, 0};    // v5 输出
                    float dcC = sqrtf(wx * wx + wz * wz);
                    for (int c = 0; c < C; ++c) {
                        float s4[4];
                        dx11oceanfft::CascadeDebug cd;
                        dx11oceanfft::cascadeDebug(c, cd);
                        // #2218 水流=整体平移 (vs_ocean_grid 同步): 两级联
                        // 均平流域采样 (显示层 c1 流向运动模糊不建模=诊断
                        // 精确场)
                        oceanSample4(&dispF[(size_t)c * N * N * 4], N,
                                     (wx - flowOffX) / (std::max)(cd.tile, 1e-3f),
                                     (wz - flowOffZ) / (std::max)(cd.tile, 1e-3f),
                                     s4);
                        // #2218 级联1几何距离衰减 (shader 同步)
                        float cFade = (c == 1)
                            ? expf(-(std::max)(dcC - 100.0f, 0.0f) * 0.025f)
                            : 1.0f;
                        float hg = (c == 0 ? hg0 : hg1) * cFade;
                        dv[0] += s4[0]; dv[1] += s4[1]; dv[2] += s4[2];
                        out[0] += s4[0] * hg;
                        out[1] += s4[1] * cd.dispScale * cFade;
                        out[2] += s4[2] * hg;
                    }
                    rawY = out[1];
                    dm = sqrtf(powf(sqrtf(dv[0] * dv[0] + dv[2] * dv[2]) *
                                       1.606f, 2.0f) + dv[1] * dv[1]);
                    yOut = out[1];
                    dx = out[0];
                    dz = out[2];
                    float df = (std::min)(expf(-(dcC - 150.0f) * 0.007f), 1.0f);
                    yOut *= df;
                };
                for (int r = 0; r < 3; ++r) {
                    const RingStat& R = rings[r];
                    int nx = (int)((R.x1 - R.x0) / R.cell);
                    int nz = (int)((R.z1 - R.z0) / R.cell);
                    std::vector<float> DX((size_t)nx * nz),
                        DZ((size_t)nx * nz), YY((size_t)nx * nz),
                        RY((size_t)nx * nz), DM((size_t)nx * nz);
                    for (int jz = 0; jz < nz; ++jz)
                        for (int jx = 0; jx < nx; ++jx) {
                            float wx = R.x0 + jx * R.cell;
                            float wz = R.z0 + jz * R.cell;
                            size_t k = (size_t)jz * nx + jx;
                            chainAt(wx, wz, RY[k], YY[k], DX[k], DZ[k], DM[k]);
                        }
                    auto pct = [](std::vector<float> v, double q) {
                        if (v.empty()) return 0.0;
                        size_t k = (size_t)(q / 100.0 * (double)(v.size() - 1));
                        std::nth_element(v.begin(), v.begin() + k, v.end());
                        return (double)v[k];
                    };
                    double foldCnt = 0;
                    double tot = (double)(nx > 1 && nz > 1 ? (nx - 1) * (nz - 1)
                                                           : 1);
                    for (int jz = 0; jz + 1 < nz; ++jz)
                        for (int jx = 0; jx + 1 < nx; ++jx) {
                            size_t k = (size_t)jz * nx + jx;
                            float a = (DX[k + 1] - DX[k]) / R.cell;   // ∂Dx/∂x
                            float d2 = (DZ[k + 1] - DZ[k]) / R.cell;  // ∂Dz/∂x
                            float c2 = (DX[k + nx] - DX[k]) / R.cell; // ∂Dx/∂z
                            float b = (DZ[k + nx] - DZ[k]) / R.cell;  // ∂Dz/∂z
                            float J = (1 + a) * (1 + b) - c2 * d2;
                            if (J < 0) foldCnt += 1.0;
                        }
                    rs[R.name] = {
                        {"cell", R.cell},
                        {"samples", nx * nz},
                        {"y_p50", pct(std::vector<float>(YY.begin(),
                                                         YY.end()), 50)},
                        {"y_p99", pct(std::vector<float>(YY.begin(),
                                                         YY.end()), 99)},
                        {"y_absmax", pct(std::vector<float>(YY.begin(),
                                                            YY.end()), 100)},
                        {"dmPhys_p50", pct(std::vector<float>(DM.begin(),
                                                              DM.end()), 50)},
                        {"dmPhys_p99", pct(std::vector<float>(DM.begin(),
                                                              DM.end()), 99)},
                        {"foldPct", foldCnt / tot * 100.0},
                        {"note", "岸坡项未建模(缺距离场); 相机距离按原点近似; "
                                 "v5链: y×dispScale, xz×horizGain(物理场), "
                                 "dmPhys=物理场位移模(1.606水平加权)"}};
                }
                j["ringStats"] = std::move(rs);
            }
            j["files"] = std::move(jfiles);
            j["ok"] = true;
            return j;
        };
        nlohmann::json res = fcc::mainThreadSync<nlohmann::json>(
            job, nlohmann::json({{"ok", false},
                                 {"error", "mainThreadSync timeout"}}),
            15000);
        out = std::move(res);
        return true;
    }
    // ④ #2218 逐帧突发采集: 连续 N 渲染帧快照 CB 416B + 位移图 mips
    //    (GPU 真实字节, 零复刻) — 背靠背帧级抖动取证
    if (!strcmp(op, "burst")) {
        int frames = args.value("frames", 120);
        int firstMip = args.value("first_mip", 2);
        std::string dir = args.value("dir", "");
        if (dir.empty()) {
            char defDir[MAX_PATH];
            GetTempPathA(MAX_PATH, defDir);
            dir = std::string(defDir) + "fcc_ocean_burst";
        }
        dx11ocean::startBurst(frames, firstMip, dir.c_str());
        out["ok"] = true;
        out["dir"] = dir;
        out["frames"] = frames;
        return true;
    }
    // ⑤ #2218 SO 顶点坐标导出 (风主令: grid数据=顶点坐标) — GPU 真实
    //    VS 输出逐帧流输出落盘, 零复刻零假设
    if (!strcmp(op, "grid_vertices")) {
        int frames = args.value("frames", 120);
        std::string dir = args.value("dir", "");
        if (dir.empty()) {
            char defDir[MAX_PATH];
            GetTempPathA(MAX_PATH, defDir);
            dir = std::string(defDir) + "fcc_grid_vertices";
        }
        CreateDirectoryA(dir.c_str(), nullptr);
        dx11oceangrid::startGridSo(frames, dir.c_str());
        out["ok"] = true;
        out["dir"] = dir;
        out["frames"] = frames;
        return true;
    }
    if (!strcmp(op, "grid_vertices_poll")) {
        int done = 0, total = 0;
        const char* err = nullptr;
        bool finished = dx11oceangrid::gridSoStatus(&done, &total, &err);
        out["ok"] = true;
        out["running"] = !finished;
        out["captured"] = done;
        out["target"] = total;
        if (err && *err) out["error"] = err;
        return true;
    }
    if (!strcmp(op, "burst_poll")) {
        dx11ocean::BurstStatus st = dx11ocean::burstStatus();
        out["ok"] = true;
        out["running"] = st.running;
        out["captured"] = st.captured;
        out["target"] = st.target;
        out["dir"] = st.dir;
        if (!st.error.empty()) out["error"] = st.error;
        return true;
    }
    out["error"] = std::string("ocean: unknown op '") + op + "'";
    return true;
}

// perf域 (#2247) — 性能诊断聚合: FPS / 帧分项(now+peak) / 进程指标 /
// 柔体步进率 / GPU pass耗时(最近完整3s窗口)。数据源=性能面板同款
// (updateFramePerfStats每帧写入, RPC线程持锁拷贝), 面板无需开启。
static bool rpcPerf(const char* op, const nlohmann::json& args,
                    nlohmann::json& out) {
    // (#13767风主令) fps_hist: 信息栏FPS 100ms采样×4096环形历史。
    // 参数 (全部可选): lastSec=最近N秒(默认全部409.6s);
    // fromSec/toSec=时间段[距现在fromSec秒, 距现在toSec秒](fromSec>toSec)。
    // 返回: 时间序最旧→最新 samples[] + 统计(min/avg/max/p1/p50/p99)。
    if (!strcmp(op, "fps_hist")) {
        float buf[4096];
        uint64_t seq = 0;
        int n = dx11FpsHistCopy(buf, 4096, &seq);
        double fromSec = 0.0, toSec = 0.0;   // 0 = 边界不裁
        bool haveRange = false;
        if (args.contains("lastSec")) {
            fromSec = args["lastSec"].get<double>();
            haveRange = true;
        } else if (args.contains("fromSec")) {
            fromSec = args["fromSec"].get<double>();
            toSec = args.contains("toSec") ? args["toSec"].get<double>() : 0.0;
            haveRange = true;
        }
        if (haveRange) {
            // 每条100ms: 样本年龄 = (n-1-i)*0.1; 保留 toSec ≤ 年龄 ≤ fromSec
            int start = 0;
            if (toSec > 0.0) {
                int k = (int)(toSec * 10.0 + 0.999999);
                start = n - k;
                if (start < 0) start = 0;
            }
            int end = n;
            if (fromSec > 0.0) {
                int k = (int)(fromSec * 10.0 + 0.999999);
                end = n - (n - k > 0 ? n - k : 0);
            }
            if (start > end) start = end;
            // 原地压缩
            int m = 0;
            for (int i = start; i < end; i++) buf[m++] = buf[i];
            n = m;
        }
        nlohmann::json samples = nlohmann::json::array();
        double sum = 0.0, mn = 1e30, mx = -1e30;
        for (int i = 0; i < n; i++) {
            samples.push_back(buf[i]);
            sum += buf[i];
            if (buf[i] < mn) mn = buf[i];
            if (buf[i] > mx) mx = buf[i];
        }
        // 百分位 (排序拷贝)
        nlohmann::json stats;
        if (n > 0) {
            std::vector<float> s(buf, buf + n);
            std::sort(s.begin(), s.end());
            auto pct = [&](double p) -> float {
                int idx = (int)(p * (n - 1) + 0.5);
                return s[idx < 0 ? 0 : (idx >= n ? n - 1 : idx)];
            };
            stats = {{"min", mn}, {"avg", sum / n}, {"max", mx},
                     {"p1", pct(0.01)}, {"p50", pct(0.50)}, {"p99", pct(0.99)}};
        }
        out["ok"] = true;
        out["hz"] = 10;          // 采样率 10Hz
        out["seq"] = seq;        // 累计采样数 (进程生命周期)
        out["n"] = n;
        out["spanSec"] = n * 0.1;
        out["samples"] = std::move(samples);
        out["stats"] = std::move(stats);
        return true;
    }
    if (!strcmp(op, "d3dtrace")) {
        // (#2808) FCC_D3DTRACE采样环形缓冲导出(rpc线程做IO, 渲染线程
        // 只抓RVA — dbghelp死锁#13782教训)。导出后用 FanSeeSee.map 离线符号化。
        wchar_t dir[MAX_PATH];
        if (!GetTempPathW(MAX_PATH, dir)) {
            out["error"] = "GetTempPathW failed";
            return true;
        }
        std::wstring p(dir);
        p += L"fcc_d3dtrace.log";
        int n = dx11TraceDump(p.c_str());
        if (n < 0) {
            out["error"] = "dump failed (file open)";
            return true;
        }
        char path8[MAX_PATH * 2] = {};
        WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, path8, sizeof path8,
                            nullptr, nullptr);
        out["ok"] = true;
        out["count"] = n;
        out["path"] = path8;
        return true;
    }
    (void)args;
    if (!strcmp(op, "stats")) {
        PerfRpcSnapshot p;
        getPerfRpcSnapshot(p);

        nlohmann::json fps;
        fps["instant"] = p.fpsInstant;   // 1000/frameMs
        fps["smooth"] = p.fpsSmooth;     // g_viewer.fps平滑值
        // (#2316裁定) last1s换源loopFps: 保持"渲染帧率"直观语义 — 原主循环
        // 迭代率口径在 pmode0 跳帧门控下与渲染脱钩 (453fps 纯迭代)。
        // 双口径主判据=presented/loop, last1s 为渲染帧率直观读数
        fps["last1s"] = dx11GetLoopFps();
        fps["avg"] = p.fpsAvg;           // 生命周期1s样本总均值
        fps["ema"] = p.fpsEma;
        fps["min"] = p.fpsMin;           // 稳定后峰值/谷值
        fps["max"] = p.fpsMax;
        fps["stable"] = p.fpsStable;
        fps["minMaxValid"] = p.minMaxValid;
        nlohmann::json hist = nlohmann::json::array();
        for (int i = 0; i < p.fpsHistCount && i < kPerfFpsHistSize; i++)
            hist.push_back(p.fpsHist[i]);
        fps["hist1s"] = std::move(hist); // 最旧→最新, 1s一采样
        // (#2316令3) 双口径: 上方 instant/last1s 等=渲染提交口径 (信息栏);
        // presented=真实 Present 成功 0.5s 窗 (上屏节拍口径 — PM submitted
        // vs presented 差值即积压/丢弃率), loop=主循环渲染率。
        // lastFrameAge>1s=渲染循环静止, 此时各 fps 字段为残留冻结值
        fps["presented"] = dx11GetPresentedFps();
        fps["loop"] = dx11GetLoopFps();
        fps["lastFrameAge"] = dx11GetLastFrameAge();
        out["fps"] = std::move(fps);

        out["frameMs"] = p.frame.frameMs;
        nlohmann::json stages = nlohmann::json::array();
        for (int i = 0; i < kPerfTimingSlots; i++) {
            const char* nm = perfTimingSlotName(i);
            if (!nm) break;
            stages.push_back({{"name", nm},
                              {"ms", p.stageNow[i]},
                              {"peakMs", p.peakMs[i]}});
        }
        out["stages"] = std::move(stages);

        nlohmann::json proc;
        proc["valid"] = p.procValid;
        proc["cpu"] = p.cpuPercent;      // 全机%(任务管理器口径)
        proc["threads"] = p.threadCount;
        proc["handles"] = p.handleCount;
        proc["memWS"] = p.workingSet;
        proc["memPrivate"] = p.privateBytes;
        proc["memPeakWS"] = p.peakWorkingSet;
        proc["gpu"] = p.gpuName;
        proc["gpuUtil"] = p.gpuUtilPercent; // <0 = n/a
        proc["vramUsage"] = p.vramUsage;
        proc["vramBudget"] = p.vramBudget;
        proc["vramDedicated"] = p.vramDedicated;
        out["proc"] = std::move(proc);

        out["softbody"] = {{"cpuStepsPerSec", p.cpuStepsPerSec},
                           {"gpuStepsPerSec", p.gpuStepsPerSec}};

        // (#2281 C2) 弱 iGPU 建着色器错峰门诊断 — 远程验证门是否生效
        // (gatedCreates>0=有建对象过门; sleepMs=累计错峰等待; lastCreateMs
        // =最近一次建对象耗时, >10ms 即发生过驱动 JIT)
        {
            int gated = 0; double sleepMs = 0.0, lastMs = 0.0;
            dx11ShaderCreateGateStats(&gated, &sleepMs, &lastMs);
            out["shaderGate"] = {{"gatedCreates", gated},
                                 {"sleepMs", sleepMs},
                                 {"lastCreateMs", lastMs}};
        }

        // (#2281 leak-audit) D3D 资源创建累计计数 — 两次采样差值=创建速率;
        // 稳态非零=泄漏点定位(buf/tex1d/tex2d/tex3d/srv/uav/rtv/dsv/
        // query/state/shader/layout/misc)
        {
            uint64_t c[13] = {};
            dx11DeviceCreateAudit(c);
            out["d3dCreates"] = {{"buf", c[0]}, {"tex1d", c[1]}, {"tex2d", c[2]},
                                 {"tex3d", c[3]}, {"srv", c[4]}, {"uav", c[5]},
                                 {"rtv", c[6]}, {"dsv", c[7]}, {"query", c[8]},
                                 {"state", c[9]}, {"shader", c[10]},
                                 {"layout", c[11]}, {"misc", c[12]}};
        }

        // GPU pass (GPU timestamp query, 最近完整3s窗口; totalMs<0=无数据)
        std::vector<std::string> labels;
        std::vector<double> avgMs;
        double totalMs = -1.0;
        int winN = 0;
        gpuprof::getLastWindowSnapshot(labels, avgMs, totalMs, winN);
        nlohmann::json gpu;
        gpu["totalMs"] = totalMs;
        gpu["windowFrames"] = winN;
        nlohmann::json passes = nlohmann::json::array();
        for (size_t i = 0; i < labels.size() && i < avgMs.size(); i++)
            passes.push_back({{"label", labels[i]}, {"ms", avgMs[i]}});
        gpu["passes"] = std::move(passes);
        out["gpu"] = std::move(gpu);
        return true;
    }
    if (!strcmp(op, "help")) {
        out["domain"] = "perf";
        out["ops"] = {"stats"};
        out["stats_fields"] = {"fps", "frameMs", "stages", "proc",
                               "softbody", "shaderGate", "gpu"};
        return true;
    }
    out["error"] = std::string("perf: unknown op '") + op + "'";
    return true;
}

// ============================================================================
// (#3415) tray 域 — 系统托盘 + 桌面快捷方式(RPC通道)
// 菜单点击回调: RPC菜单项携带 rpc:"domain/op", 点击时转发 fccRpcDispatch。
// 全部操作经 mainThreadSync 编组主线程(托盘窗口主线程域)。
// ============================================================================
#ifdef _WIN32

static std::vector<std::pair<std::string, std::string>> s_trayRpcItems; // id → (domain, op)
static std::mutex s_trayRpcMutex;

static void trayRpcDispatchTarget(int id) {
    std::pair<std::string, std::string> target;
    {std::lock_guard<std::mutex> lk(s_trayRpcMutex);
     if (id >= 0 && id < (int)s_trayRpcItems.size()) target = s_trayRpcItems[id];}
    if (target.first.empty()) return;
    fccRpcDispatch(target.first.c_str(), target.second.c_str(), "{}");
}

static void trayRpcMenuTrampoline(void* userdata) {
    trayRpcDispatchTarget((int)(intptr_t)userdata);
}

// (#16625) 悬浮事件RPC目标: 单槽(enterId/leaveId), 类型感知回调区分进入/离开
struct TrayRpcHoverSlot { int enterId = -1; int leaveId = -1; };
static std::vector<TrayRpcHoverSlot> s_trayHoverSlots;
static std::mutex s_trayHoverMutex;

static void trayRpcHoverEnterCB(void* userdata) {
    int slot = (int)(intptr_t)userdata;
    int id = -1;
    {std::lock_guard<std::mutex> lk(s_trayHoverMutex);
     if (slot >= 0 && slot < (int)s_trayHoverSlots.size()) id = s_trayHoverSlots[slot].enterId;}
    if (id >= 0) trayRpcDispatchTarget(id);
}
static void trayRpcHoverLeaveCB(void* userdata) {
    int slot = (int)(intptr_t)userdata;
    int id = -1;
    {std::lock_guard<std::mutex> lk(s_trayHoverMutex);
     if (slot >= 0 && slot < (int)s_trayHoverSlots.size()) id = s_trayHoverSlots[slot].leaveId;}
    if (id >= 0) trayRpcDispatchTarget(id);
}

static bool rpcTray(const char* op, const nlohmann::json& args, nlohmann::json& out) {
    if (!strcmp(op, "show")) {
        std::string icon = args.value("icon", "");
        std::string tip = args.value("tooltip", "");
        bool ok = fcc::mainThreadSync<bool>([icon, tip] {
            return trayInstall(icon.c_str(), tip.c_str()); }, false);
        out["ok"] = ok;
        return true;
    }
    if (!strcmp(op, "hide")) {
        fcc::mainThreadSync<bool>([] { trayUninstall(); return true; }, true);
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "set_icon")) {
        std::string icon = args.value("icon", "");
        bool ok = fcc::mainThreadSync<bool>([icon] {
            return traySetIcon(icon.c_str()); }, false);
        out["ok"] = ok;
        return true;
    }
    if (!strcmp(op, "is_active")) {
        out["active"] = fcc::mainThreadSync<bool>([] { return trayIsActive(); }, false);
        return true;
    }
    if (!strcmp(op, "menu_add")) {
        std::string label = args.value("label", "");
        std::string rpcTarget = args.value("rpc", "");   // "domain/op"
        std::string domain, subOp;
        size_t slash = rpcTarget.find('/');
        if (slash != std::string::npos) {
            domain = rpcTarget.substr(0, slash);
            subOp = rpcTarget.substr(slash + 1);
        }
        if (domain.empty() || subOp.empty()) {
            out["error"] = "tray/menu_add: 'rpc' required as \"domain/op\"";
            return true;
        }
        int id;
        {std::lock_guard<std::mutex> lk(s_trayRpcMutex);
         id = (int)s_trayRpcItems.size();
         s_trayRpcItems.push_back({domain, subOp});}
        fcc::mainThreadSync<bool>([label, id] {
            trayMenuAdd(label.c_str(), trayRpcMenuTrampoline, (void*)(intptr_t)id);
            return true; }, true);
        out["ok"] = true;
        out["id"] = id;
        return true;
    }
    if (!strcmp(op, "menu_separator")) {
        fcc::mainThreadSync<bool>([] { trayMenuSeparator(); return true; }, true);
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "menu_clear")) {
        fcc::mainThreadSync<bool>([] { trayMenuClear(); return true; }, true);
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "hover_set")) {
        // (#16625) 悬浮进入/离开事件 → RPC目标("domain/op", 触发时转发fccRpcDispatch)
        std::string enterRpc = args.value("enter", "");
        std::string leaveRpc = args.value("leave", "");
        auto allocTarget = [](const std::string& t) -> int {
            size_t slash = t.find('/');
            if (slash == std::string::npos || slash == 0 || slash + 1 >= t.size()) return -1;
            std::lock_guard<std::mutex> lk(s_trayRpcMutex);
            int id = (int)s_trayRpcItems.size();
            s_trayRpcItems.push_back({t.substr(0, slash), t.substr(slash + 1)});
            return id;
        };
        int enterId = allocTarget(enterRpc);
        int leaveId = allocTarget(leaveRpc);
        if (enterId < 0 && leaveId < 0) {
            out["error"] = "tray/hover_set: 'enter'/'leave' required as \"domain/op\"";
            return true;
        }
        int slot;
        {std::lock_guard<std::mutex> lk(s_trayHoverMutex);
         slot = (int)s_trayHoverSlots.size();
         s_trayHoverSlots.push_back({enterId, leaveId});}
        fcc::mainThreadSync<bool>([slot, enterId, leaveId] {
            traySetHoverEvents(enterId >= 0 ? trayRpcHoverEnterCB : nullptr,
                               leaveId >= 0 ? trayRpcHoverLeaveCB : nullptr,
                               (void*)(intptr_t)slot);
            return true; }, true);
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "shortcut_create")) {
        std::string name = args.value("name", "");
        std::string a = args.value("args", "");
        std::string icon = args.value("icon", "");
        bool ok = fcc::mainThreadSync<bool>([name, a, icon] {
            return trayCreateDesktopShortcut(name.c_str(), a.c_str(), icon.c_str()); }, false);
        out["ok"] = ok;
        return true;
    }
    if (!strcmp(op, "help")) {
        out["domain"] = "tray";
        out["ops"] = {"show", "hide", "set_icon", "is_active",
                      "menu_add", "menu_separator", "menu_clear",
                      "hover_set", "shortcut_create"};
        out["show_fields"] = {"icon(optional .ico path, empty=default fcc.ico)", "tooltip"};
        out["menu_add_fields"] = {"label", "rpc(\"domain/op\" dispatched on click)"};
        out["hover_set_fields"] = {"enter(optional \"domain/op\")", "leave(optional \"domain/op\")"};
        out["shortcut_create_fields"] = {"name", "args(exe args: --lua <script> / plugin subcommand)", "icon"};
        return true;
    }
    out["error"] = std::string("tray: unknown op '") + op + "'";
    return true;
}
#else
static bool rpcTray(const char* op, const nlohmann::json&, nlohmann::json& out) {
    out["error"] = std::string("tray domain is Windows-only (op='") + op + "')";
    return true;
}
#endif

} // namespace

const char* fccRpcDispatch(const char* domain, const char* op,
                           const char* jsonArgs) {
    static thread_local std::string s_buf;
    if (!domain || !op) {
        s_buf = "{\"error\":\"missing domain/op\"}";
        return s_buf.c_str();
    }
    nlohmann::json out;
    bool handled = false;
    try {
        nlohmann::json args = parseArgs(jsonArgs);
        // #3114 数据驱动域分发表(替代 strcmp 链; particle/node 特殊域在表前处理)
        struct RpcDomainHandler { const char* name; bool (*fn)(const char*, const nlohmann::json&, nlohmann::json&); };
        static const RpcDomainHandler kDomains[] = {
            {"app", rpcApp}, {"env", rpcEnv}, {"ui", rpcUi}, {"capture", rpcCapture},
            {"xgl", fccrpc::rpcXgl}, {"audio", rpcAudio}, {"fbx", fccrpc::rpcFbx},
            {"overlay", fccrpc::rpcOverlay}, {"physics", fccrpc::rpcPhysics},
            {"editor", fccrpc::rpcEditor}, {"media", fccrpc::rpcMedia}, {"video", fccrpc::rpcVideo},
            {"shader", rpcShader}, {"fs", rpcFs}, {"model", fccrpc::rpcModel}, {"fpk", rpcFpk},
            {"market", rpcMarket}, {"extpay", rpcExtPay}, {"paysite", rpcPaySite},
            {"log", rpcLog}, {"debug", rpcDebug}, {"llm", fccrpc::rpcLlm},
            {"cursor", fccrpc::rpcCursor}, {"net", fccrpc::rpcNet}, {"hotreload", rpcHotreload},
            {"plugin", rpcPlugin}, {"ocean", rpcOcean}, {"ripples", rpcRipples},
            {"sky", rpcSky},   // #2730
            {"airwave", rpcAirwave},   // 声浪事件/驱散开关(无UI, 仅RPC)
            {"perf", rpcPerf},
            {"tray", rpcTray},   // (#3415) 系统托盘+桌面快捷方式
            {"autostart", rpcAutostart},   // (#16627) 登录自启动注册
        };
        if (!strcmp(domain, "particle")) {
            // (#2517) 快速渲染旁路态(WARP无档、非3D查看器会话): lua/插件经RPC
            // 的特效运行类操作统一拒绝 — 与input_handler旁路action禁用契约同源。
            // 3D查看器自身的粒子装配走C++直调registry API不经此域, 不受影响;
            // 否则管线一旦被查看器初始化, papers等ambient lua会在"特效:无"档位
            // 偷偷跑起来(WARP负载+档位契约双违规)。
            if (aq::fastRenderBypass()) {
                out["error"] = "particle: fx bypass (fast render mode)";
                s_buf = out.dump();
                return s_buf.c_str();
            }
            handled = fccrpc::rpcParticle(op, args, out);
        }
        else if (!strcmp(domain, "node")) {
            // 引擎 Node/Entity 域(refine-plan P0): op/args 协议与 host ABI v46
            // engine_rpc 完全一致(engine/engine_rpc.h); 任意线程→主线程路由内建于通道。
            const char* r = engine::engineRpcDispatch(op, jsonArgs ? jsonArgs : "{}");
            out = r ? nlohmann::json::parse(r, nullptr, false) : nlohmann::json();
            if (out.is_discarded()) out = {{"error", "invalid engine rpc result"}};
            handled = true;
        }
        else {
            bool found = false;
            for (const auto& dm : kDomains) {
                if (!strcmp(domain, dm.name)) { handled = dm.fn(op, args, out); found = true; break; }
            }
            if (!found) {
                // v37: 多插件RPC域注册表 — 声明了该域的插件桥优先;
                // v34: 单桥兼容(未升级注册的旧插件); 均未命中回落报错。
                // 桥结果=完整JSON字符串(插件侧编码), 直接透传(绕过本函数的
                // out dump — 桥负责保证合法JSON)。
                if (auto bridge = PluginHost::findExtRpcDomainBridge(domain)) {
                    const char* r = bridge(domain, op, jsonArgs ? jsonArgs : "{}");
                    if (r && *r) {
                        s_buf = r;
                        return s_buf.c_str();
                    }
                }
                if (auto bridge = PluginHost::extRpcBridge()) {
                    const char* r = bridge(domain, op, jsonArgs ? jsonArgs : "{}");
                    if (r && *r) {
                        s_buf = r;
                        return s_buf.c_str();
                    }
                }
                out["error"] = std::string("unknown domain '") + domain + "'";
                handled = true;
            }
        }
    } catch (const std::exception& e) {
        out.clear();
        out["error"] = std::string("exception: ") + e.what();
        handled = true;
    } catch (...) {
        out.clear();
        out["error"] = "unknown exception";
        handled = true;
    }
    (void)handled;
    try {
        // replace错误处理器 — 结果含非法UTF-8(如坏fbx内 mesh/贴图
        // 名)时 strict dump 抛异常且此处已脱离上方try, 异常会杀死HTTP/插件线程
        s_buf = out.dump(-1, ' ', false,
                         nlohmann::json::error_handler_t::replace);
    } catch (const std::exception& e) {
        s_buf = std::string("{\"error\":\"result encode failed: ") +
                e.what() + "\"}";
    } catch (...) {
        s_buf = "{\"error\":\"result encode failed\"}";
    }
    return s_buf.c_str();
}
