// ============================================================================
// debug_server.cpp — HTTP 远程调试服务实现 (WinSock2, 零第三方依赖)
//
// 设计要点:
//   - HTTP/1.1 子集: 请求行 + 头部 + Content-Length body; 响应一律
//     Connection: close(curl/浏览器/python requests 全兼容);
//   - /lua 结果路由: fcc_lua_poll 弹出的是全局完成队列, 可能是并发任务的
//     结果 → 非本任务结果 stash 到 map 供其它等待者命中;
//   - 全部 JSON 响应带 CORS 头(允许浏览器控制台直接 fetch 远程调试)。
// ============================================================================
#define _CRT_SECURE_NO_WARNINGS
#include "crt_safe.h"
#include "debug_server.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <tlhelp32.h>   // (G-6 #3111) /perf/threads: 逐线程 CPU(GetThreadTimes)
#include <psapi.h>      // (G-6 #3111) 线程起始地址所属模块名(GetModuleBaseNameW)
#pragma comment(lib, "ws2_32.lib")
#endif

#include <algorithm>  // (G-6 #3111) perf端点: sort/percentile、max
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>    // strtol/atoll(query参数解析)
#include <cstring>
#include <fstream>    // ImageFileToPngBase64读图片文件
#include <iterator>   // istreambuf_iterator
#include <map>
#include <mutex>
#include <thread>

#include <nlohmann/json.hpp>

#include "vendored_stb_write.h"   // /screenshot PNG编码(stbi_write_png_to_func)
#include "stb_image.h"         // LLM截图助手: PNG解码(降采样重编码)

// (#2219) ImGui 窗口列举/截图 — tick 在渲染线程(ImGui 上下文线程)消费。
// imgui.h 声明全局 operator new, 必须在命名空间外 include。
#include "imgui.h"
#include "imgui_internal.h"    // ImGuiWindow/GImGui (窗口表遍历)

#include "env.h"
#include "fcc_rpc.h"
#include "fcc_version.h"
#include "log.h"
#include "worker_pool.h"   // #3115 命名线程生命周期（连接处理池，停止即回收）
#include "wake_registry.h"   // 序16: 唤醒源注册表(采集条件注册+notify)
#include "str_convert.h"  // utf8ToWide/wideToUtf8: 重启命令行中文路径零编码损耗
#include "plugins/plugin_host.h"
#include "viewer.h"
#include "main_dispatch.h"  // (#2220) mainThreadSync: /input_hittest 主线程查询
#include "gpu_profiler.h"   // (G-6 #3111) /perf/gpu pass级聚合
#include "lock_stats.h"     // (G-6 #3111) /perf/locks 锁竞争度

// model域渲染核心(实现在 model_rpc.cpp; /model_render与
// rpc model.render 同一数据通路, 本端点直出PNG字节)
namespace fccrpc {
bool modelRenderRgba(const nlohmann::json& args, std::vector<uint8_t>& outRgba,
                     int& outW, int& outH, bool& outAlpha, std::string& err);
bool modelEncodePng(const uint8_t* rgbaPremul, int w, int h, bool withAlpha,
                    std::vector<uint8_t>& out);
} // namespace fccrpc

// (#2220) /input_hittest 查询依赖 — extern "C" 不允许块作用域, 提到文件级
extern HWND g_hwnd;                              // platform_win32.cpp
extern "C" bool fccIsPointInteractive(int screenX, int screenY);  // main_dx11.cpp

// (G-6 #3111) 帧节拍观测三元组 — dx11_context.cpp 实现, /perf/idle|/perf/wake
// 用于判定"渲染循环静止=空闲态"与测量唤醒后首帧延迟
extern double dx11GetPresentedFps();
extern double dx11GetLoopFps();
extern double dx11GetLastFrameAge();


namespace {

constexpr int kDefaultPort = 8620;
constexpr size_t kMaxBody = 8 * 1024 * 1024;  // 8MB(大lua脚本)
constexpr int kMaxConcurrent = 8;

// RGBA内存编码器(定义在文件后部, HTTP连接线程调用) — /screenshot 与
// /fs_screenshot、fs域RPC共用
bool encodePngFromRgba(const std::vector<uint8_t>& rgba, int w, int h,
                       std::vector<uint8_t>* out);
bool encodeBmpFromRgba(const std::vector<uint8_t>& rgba, int w, int h,
                       std::vector<uint8_t>* out);

std::atomic<bool> s_running{false};
std::atomic<int> s_port{-1};
bool s_bindAll = false;  // --host 显式指定时 true → 绑定全部接口(默认仅回环)

std::atomic<int> s_active{0};
std::thread s_acceptThread;
SOCKET s_listenSock = INVALID_SOCKET;
std::atomic<bool> s_wsaInited{false};

// #3115: HTTP 连接处理改固定 N worker 池（旧版每连接 std::thread(...).detach() =
// 无主线程：退出期 /screenshot 等在已释放的 DX11 device / 静态上访问 = 悬垂）。
// 在飞 socket 登记，debugServerStop 时 shutdown(SD_BOTH) 解阻塞 recv → worker 退出。
fcc::threads::WorkerPool* s_clientPool = nullptr;
std::mutex s_liveSockMtx;
std::vector<SOCKET> s_liveSocks;

// ---- /lua 结果路由(跨连接共享: 并发请求各等各的 taskid) ----
std::mutex s_resultMtx;
std::map<int64_t, std::string> s_stashedResults;  // taskId → output(他任务结果暂存)

// ----------------------------------------------------------------------------
// 小工具
// ----------------------------------------------------------------------------
std::string urlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            int h = hex(s[i + 1]), l = hex(s[i + 2]);
            if (h >= 0 && l >= 0) {
                out += (char)((h << 4) | l);
                i += 2;
                continue;
            }
        }
        if (s[i] == '+') { out += ' '; continue; }
        out += s[i];
    }
    return out;
}

// base64解码(RFC 4648; /original_image?max_dim= PNG直出用)
static std::vector<uint8_t> b64DecodeLocal(const std::string& s) {
    static short rev[256];
    static bool init = [] {
        memset(rev, -1, sizeof(rev));
        const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
                        "0123456789+/";
        for (int i = 0; t[i]; i++) rev[(unsigned char)t[i]] = (short)i;
        return true;
    }();
    (void)init;
    std::vector<uint8_t> out;
    out.reserve(s.size() / 4 * 3 + 3);
    unsigned acc = 0;
    int bits = 0;
    for (char c : s) {
        if (c == '=' || c == '\n' || c == '\r') continue;
        short v = rev[(unsigned char)c];
        if (v < 0) continue;
        acc = (acc << 6) | (unsigned)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((uint8_t)((acc >> bits) & 0xFF));
        }
    }
    return out;
}

bool sendAll(SOCKET s, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, data + sent, (int)(len - sent), 0);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

void sendJson(SOCKET s, int httpStatus, const nlohmann::json& j,
              bool pretty = false) {
    // dump全程异常装甲 — json含非法UTF-8(如LuaJIT错误消息截断多字节字符)时
    // strict dump 抛 type_error 316, 统一降级为 replace 错误处理器重试。
    // pretty=true → 2空格缩进(?pretty=1, 浏览器阅读友好); 缺省紧凑。
    std::string body;
    try {
        body = j.dump(pretty ? 2 : -1, ' ', false,
                      nlohmann::json::error_handler_t::replace);
    } catch (const std::exception& e) {
        body = std::string("{\"error\":\"response encode failed: ") +
               e.what() + "\"}";
    } catch (...) {
        body = "{\"error\":\"response encode failed\"}";
    }
    const char* statusText = (httpStatus == 200) ? "OK"
                             : (httpStatus == 404) ? "Not Found"
                             : (httpStatus == 400) ? "Bad Request"
                                                   : "Internal Server Error";
    char header[512];
    int hn = snprintf(header, sizeof(header),
                      "HTTP/1.1 %d %s\r\n"
                      "Content-Type: application/json; charset=utf-8\r\n"
                      "Access-Control-Allow-Origin: *\r\n"
                      "Content-Length: %zu\r\n"
                      "Connection: close\r\n\r\n",
                      httpStatus, statusText, body.size());
    if (hn > 0) {
        sendAll(s, header, (size_t)hn);
        sendAll(s, body.data(), body.size());
    }
}

// ----------------------------------------------------------------------------
// /lua — 异步执行 + 等待结果
// ----------------------------------------------------------------------------
nlohmann::json handleLuaExec(const std::string& code, int timeoutMs) {
    nlohmann::json out;
    int64_t taskId = plugins().luaExec(code.c_str());
    if (taskId <= 0) {
        out["ok"] = false;
        out["error"] = "lua plugin not ready (fcc_lua_plugin.dll missing or "
                       "not initialized)";
        return out;
    }
    // 先查 stash(结果可能早已被别的连接 poll 出来)
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeoutMs);
    char buf[65536];
    while (true) {
        {
            std::lock_guard<std::mutex> lk(s_resultMtx);
            auto it = s_stashedResults.find(taskId);
            if (it != s_stashedResults.end()) {
                out["ok"] = true;
                out["output"] = it->second;
                s_stashedResults.erase(it);
                return out;
            }
        }
        int64_t rid = plugins().luaPoll(buf, sizeof(buf));
        if (rid == taskId) {
            std::string result(buf);
            // 错误标记(fcc_lua_poll 追加 "[LUA_ERROR: msg]")
            size_t epos = result.find("[LUA_ERROR: ");
            if (epos != std::string::npos) {
                out["ok"] = false;
                out["output"] = result.substr(0, epos);
                out["error"] = result.substr(epos + 12,
                                              result.size() - epos - 13);
            } else {
                out["ok"] = true;
                out["output"] = std::move(result);
            }
            return out;
        }
        if (rid > 0) {
            // 其它任务的结果 → stash
            std::lock_guard<std::mutex> lk(s_resultMtx);
            if (s_stashedResults.size() > 64) s_stashedResults.clear();
            s_stashedResults[rid] = buf;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            out["ok"] = false;
            out["error"] = "timeout waiting lua result";
            return out;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

// ----------------------------------------------------------------------------
// /help — 所有接口+说明 (GET / 无参数默认返回本帮助)
// 内容与 handleClient 路由、fccRpcDispatch 域一一对应; 端点/域增删时同步
// 维护本表(单一事实来源, 防漂移)。
// ----------------------------------------------------------------------------
nlohmann::json buildHelpJson() {
    using nlohmann::json;
    json h;
    h["service"] = "fcc debug-server";
    h["version"] = std::string(FCC_VERSION_STR);
    h["port"] = s_port.load();
    h["note"] =
        "所有响应 JSON 带 CORS 头, Connection: close; 服务仅在显式传 "
        "--debug-server [port] 时启动(调试模式), 默认仅回环(--host 显式才绑全部网卡)";

    // ---- HTTP 端点 ----
    json eps = json::array();
    auto ep = [&eps](const char* method, const char* path, const char* desc) {
        eps.push_back({{"method", method}, {"path", path}, {"desc", desc}});
    };
    ep("GET", "/", "帮助: 全部接口+说明 (与 /help 相同; #1911)");
    ep("GET|POST", "/help[?pretty=1]",
       "帮助: 全部HTTP端点+RPC域+说明 (pretty=1 → 2空格缩进排版, 浏览器"
       "阅读友好; #1911)");
    ep("GET", "/health", "存活检查: {status, version, app.*}");
    ep("GET", "/perf/gpu",
       "(G-6 #3111) gpuprof pass级聚合: {totalMs, frames, windowSec, ageSec, "
       "idleNoRender, passes:[{label, ms(段GPU均值), hits(执行帧计数), "
       "hitsPerSec]} — 空闲态 ageSec>1=窗口不滚动(无渲染)");
    ep("GET", "/perf/locks[?reset=1&window_ms=]",
       "(G-6 #3111) 锁竞争度: texture域全部锁计时快照{acquires, blocked(获取"
       "时等待), waitUs, maxWaitUs, holdUs, maxHoldUs, tryFails}; reset=1 清零"
       "后可配 window_ms 采一段窗口增量");
    ep("GET", "/perf/threads[?sample_ms=1000]",
       "(G-6 #3111) 逐线程CPU增量(GetThreadTimes): {windowMs, threadCount, "
       "sumCpuUs, top:[{tid, cpuUs, cpuPctCore}]} — 空闲态轮询线程归因");
    ep("GET|POST", "/perf/wake?source=sync|screenshot&n=20",
       "(G-6 #3111) 唤醒延迟探针: sync=mainThreadSync空任务(主循环pump消费), "
       "screenshot=抓取请求(休眠门唤醒项→首帧tick) → {latency:{min/p50/p95/"
       "max/avgMs}, timeouts}");
    ep("GET", "/perf/idle[?seconds=10]",
       "(G-6 #3111) 空闲态合成基线一次取全: procCpu(全机%/单核%) + threads + "
       "locks(窗口增量与竞争率) + gpu(pass计数) + frame(presented/loop/"
       "lastFrameAge) + wake(sync/screenshot延迟分布)");
    ep("GET", "/perf/env[?n=200]",
       "(#3190) env读路径微基准: simple=config.display.preload_count(表区简单"
       "键)×n + fallback=config.llm.api_key(退全量快照键)×min(n,20) + "
       "dumpConfig=dumpJson(config.*)×5 — 只出耗时统计不回显字段值; "
       "env读放大修复前后对比");
    ep("GET", "/actions",
       "全部可调用UI动作清单(内置keybind+插件, 含desc/category)");
    ep("POST", "/action/<name>",
       "同步触发UI动作(主线程执行完才返回; 语义=键盘keybind, 覆盖所有模式"
       "所有UI功能, 自动化测试友好)");
    ep("GET", "/screenshot?x=&y=&w=&h=[&fmt=bmp|png]",
       "渲染帧区域抓取(只截fcc自渲染内容; 无坐标参数默认=图片显示区"
       "viewer.imgRect; 默认PNG, fmt=bmp=24bpp兼容; #2219 layer=all|imgui="
       "抓backbuffer全帧含ImGui全部UI层, 此时坐标=客户区像素)");
    ep("GET", "/original_image[?info=1|max_dim=N]",
       "#2299: 当前图片原图直出 — 无参=原图文件字节(浏览器可直看/下载); "
       "info=1=JSON元数据{path,w,h,bytes}(头探测); max_dim=N=box降采样"
       "PNG直出");
     ep("GET", "/fs_screenshot?x=&y=&w=&h=[&fmt=bmp|png]",
        "全屏粒子(FS)层区域抓取(独立RT+DComp合成层, /screenshot 抓不到)");
    ep("GET|POST", "/ui_windows",
       "#2219: 列举全部 ImGui 窗口 → {windows:[{name,full_name,pos,size,"
       "visible,collapsed},...]} (渲染线程下一帧快照)");
    ep("GET", "/window_screenshot?name=<显示名|全名|前缀>[&fmt=bmp|png]",
       "#2219: 截取指定 ImGui 窗口内容(矩形含标题栏, 从backbuffer全帧裁剪) "
       "→ PNG/BMP 直出; 窗口名先 GET /ui_windows 列出");
    ep("GET", "/env[?prefix=]",
       "Env全量快照(可选前缀过滤: config. / viewer. / app.)");
    ep("GET", "/env/<name>", "读单字段: {name, value}");
    ep("POST", "/env/<name> (body=JSON值)",
       "热写字段(同设置面板路径; 只读/不存在/类型不符报错)");
    ep("POST", "/lua (body=lua代码, ?timeout=ms)",
       "异步执行lua → {ok, output}(print输出+返回值; timeout缺省15s上限"
       "120s)");
    ep("GET|POST", "/rpc/<domain>/<op> (body=JSON参数)",
       "通用RPC(域清单见rpc_domains; GET适合只读查询)");
    ep("POST", "/reload_error[?title=&label=&toast=] (body=错误文本或JSON)",
       "#2027: 直发热重载报错 — 追加到报错窗口(自动弹出并滚动到最新条目); "
       "body=原始多行错误文本, 或JSON {text,title,label,toast}");
    ep("POST", "/reload_info[?label=&toast=1] (body=JSON)",
       "#2027: 直发热重载成功报告 — 仅报错窗口已打开时追加(关闭时静默丢弃)");
    ep("GET|POST", "/restart[?args=<新参数>|body={\"args\":...}]",
       "重启进程(默认原命令行重放; 2s延迟后新实例接管, workdir保留)");
    ep("GET|POST", "/model_render?src=fbx|particle&...",
       "单模型渲染PNG直出(GET query或POST JSON body; 参数同rpc "
       "model.render: 视角yaw/pitch/dist/fov/光照/w/h/path_out等)");
    ep("GET", "/log",
       "统一日志info: {enabled,path,fileBytes,fileLines,...} "
       "(单文件%TEMP%\\fcc_log.txt, 总量512MB自动压缩)");
    ep("GET", "/log/tail?n=50",
       "日志尾部n行(内存环形缓冲, 无文件IO; 返回{lines:[{seq,fileLine,text}]}");
    ep("GET", "/log/read?from=1&n=100",
       "日志随机访问: 文件第from行(1基)起n行(跨会话全量)");
    ep("GET", "/log/search?q=xx&limit=100&from_end=1",
       "日志搜索: 大小写不敏感子串, from_end=1取最新limit条");
    ep("POST", "/log/clear", "清空日志文件+内存缓冲");
    ep("POST", "/input (body={type,x,y|button|wx,wy})",
       "#2410 合成ImGui输入(mouse_move/mouse_down/mouse_up/mouse_wheel)"
       " — 主线程直投io事件(绕过Win32消息链, 不动真实鼠标键盘; "
       "自动化UI交互测试; 事件下一帧生效)");
    h["endpoints"] = std::move(eps);

    // ---- RPC 域(/rpc/<domain>/<op> 与 lua fcc.rpc 共用) ----
    json doms = json::array();
    auto dom = [&doms](const char* name, const char* desc, json ops) {
        doms.push_back({{"domain", name},
                        {"desc", desc},
                        {"ops", std::move(ops)}});
    };
    dom("app", "应用信息/重启/截图/原图/安全退出/多语言/空白图片/缩略图刷新/API自发现",
        {"info", "restart", "screenshot", "screenshot_file", "original_image",
         "exit", "i18n", "open_blank", "set_scale", "refresh_thumb", "help"});
    dom("env", "Env字段读写(config.* 193字段全热改; viewer.*/app.* 只读)",
        {"get", "set", "list", "dump"});
    dom("ui",
        "UI动作(=键盘keybind同路径): actions清单 / trigger异步(下一帧) / "
        "trigger_sync同步(默认500ms超时); #2027: reload_error/reload_info="
        "直发热重载报错/成功报告到报错窗口(同HTTP /reload_error)",
        {"actions", "trigger", "trigger_sync", "reload_error", "reload_info"});
    dom("overlay",
        "属性线框(kind: cloth/water/sky/ground/prop/ornament/face/forest/"
        "grass; points=归一化坐标[[x,y]...]左上原点, rect=true→4角点矩形; "
        "修改自动触发布料rebuild; 响应含曲线快照+bbox_norm+screen_rect坐标)",
        {"kinds", "list", "add", "remove", "clear", "set_kind", "set_inverted",
         "set_points", "set_physics", "undo", "redo", "curve_physics"});
    dom("physics",
        "本图物理参数(PhysicsParams全字段: 布料/全图布料/微风/声浪/设置覆盖) "
        "get=当前有效+覆盖快照 / set={字段:值}(apply+持久化) / reset=清除本图"
        "覆盖 / global=全局默认读写 — 物理参数窗口/声浪面板全API化",
        {"get", "set", "reset", "global"});
    dom("editor",
        "照片编辑器全API化: new_canvas空白画布/stroke画笔笔画(GPU同鼠标路径)/"
        "draw图元(line|rect|ellipse|circle|polygon|polyline, filled填充)/"
        "fill油漆桶/gradient渐变/text文字/select选区(rect|ellipse|lasso|magic|"
        "all|none|invert)/layer.*(增删改/激活/合并)/adjust调光调色/filter滤镜/"
        "get_pixels={x,y,w,h,layer?=-1}像素直读b64 RGBA8(合成或指定图层; AI修图"
        "反馈闭环)/set_pixels={x,y,w,h,b64,layer?}像素直写(脏区自动)/"
        "undo/redo/save; 坐标=画布像素(或norm:true归一化); 响应含change_rect+"
        "bbox_norm+screen_rect",
        json::array({"info", "new_canvas", "enter", "exit", "tool", "brush",
                     "stroke", "draw", "fill", "gradient", "text", "select",
                     "vector_set", "sim_rmb_draw",
                     "layer.list", "layer.dump", "layer.add", "layer.remove", "layer.set",
                     "layer.activate", "layer.duplicate", "layer.merge_down",
                     "layer.merge_visible", "layer.move", "adjust", "filter",
                     "get_pixels", "set_pixels", "undo", "redo", "save"}));
    dom("particle",
        "粒子系统查询/控制/发射器/贴图/网格(粒子owner线程路由已内置)",
        json::array({"info", "select_type", "select_variant", "variant_pick",
                     "emitters.add",
                     "emitters.remove", "emitters.update", "emitters.clear",
                     "set_mouse_attract", "set_params", "get_params",
                     "set_panel_params", "set_pixels", "set_mesh",
                     "set_mesh_fbx", "set_texture_fbx", "model_to_particle",
                     "restore_mesh", "register_type", "unregister_type",
                     "register_variant", "ensure_slots", "kill_type",
                     "kill_all", "world_info", "mesh_info", "fs_list",
                     "dump_mesh", "dump_particles", "slot_info",
                     "track_start", "track_stop", "track_status", "track_export",
                     "atlas_debug", "export_atlas"}));
    dom("fbx",
        "FBX模型加载/动画播放/材质相机/网格解析(viewer类op走主线程; "
        "mesh组解析=独立场景不碰viewer)",
        json::array({"load", "unload", "info", "model_list", "anim_list",
                     "pause", "speed", "loop", "seek", "anim", "orbit",
                     "auto_rotate", "pbr", "cam", "clear_color",
                     "mesh_snapshot", "mesh_groups", "mesh_verts",
                     "mesh_release", "model_to_particle"}));
    dom("media", "媒体播放/立体声/VR投影(#1863)",
        {"status", "set_stereo", "set_vr_view", "set_fov", "set_out_proj"});
    dom("video",
        "视频播放控制(与面板/键盘同路径): info=全量快照(含源分辨率frame_w/h"
        "与SW实际渲染分辨率render_w/h — render<frame=SW降尺度诊断#9708, "
        "est_fps/gpu_path/tracks)",
        json::array({"info", "seek", "seek_relative", "pause", "resume",
                     "toggle_pause", "set_paused", "set_volume", "set_speed",
                     "set_loop", "frame_step", "position", "duration"}));
    dom("xgl",
        "Lua自注册渲染/计算管线(vs+fs→render末实例化绘制, cs→"
        "update末dispatch, buffers≤4→SSBO binding20..23; 自动uniform: "
        "uTime/uScreenSize/uInstanceCount/uBufferCount; GL操作owner线程)",
        json::array({"pipeline_register", "buffer_upload", "buffer_count",
                     "uniforms", "pipeline_remove", "pipelines"}));
    dom("audio",
        "通用文件音频播放(WAV直解析/OGG异步解码→XAudio2; play路径"
        "相对exe目录, 绝对路径透传; play={path,volume,loop,x?,y?}→id"
        "(带x/y=3D空间化: 2D等功率声像+距离衰减), pos={id,x,y}移动声源"
        "实时重算, listener={x?,y?,ref_dist?,rolloff?,pan_range?}听者"
        "与衰减模型(OpenAL式att=ref/(ref+rolloff*(d-ref))), "
        "stop/stop_all/volume/master/status)",
        json::array({"play", "pos", "listener", "stop", "stop_all", "volume",
                     "master", "status"}));
    dom("shader",
        "shader运行时注入+热重载(args={hook, code}, code空=清除; 源标记行"
        "替换, ≤500ms经热重载组重建生效)",
        {"set_inject", "info"});
    dom("fs", "全屏粒子(FS)层: 发射器清单/截图(png_b64或写文件)/atlas导出",
        {"list", "screenshot", "export_atlas"});
    dom("model",
        "模型浏览/离屏渲染(#1877; 场景缓存与fbx.mesh_groups共用; 返回ptr/"
        "b64两形态, /model_render端点同源)",
        json::array({"fbx_load", "fbx_list", "fbx_model", "fbx_anim", "render",
                     "buf_release", "fbx_release"}));
    dom("market",
        "插件/扩展市场(设置「扩展」页同源; #2059): search=搜索GitHub"
        "(fcc-plugin-*/fcc-extension-*) / download={repo|url}下载zip解压"
        "安装到 plugins/或extensions/(busy时ok=false) / cancel=取消当前下载"
        "任务 / remove={kind:extension|plugin,name}删除非内置插件/扩展 / "
        "add_local={dir}添加本地目录为扩展/插件(自动识别,不复制,即时装载,"
        "「添加本地扩展」按钮同源#9320) / remove_local={dir}移除注册(本地"
        "文件不动) / list_local={kind}已注册本地目录清单 / "
        "status=任务与结果快照(download.phase=downloading|installing)",
        {"search", "download", "cancel", "remove", "add_local", "remove_local",
         "list_local", "status"});
    dom("log",
        "统一日志查询(单文件%TEMP%\\fcc_log.txt, 512MB自动压缩): info=文件"
        "状态 / tail{n}=尾部行(环形缓冲) / read{from,n}=随机访问(文件行号) / "
        "search{q,limit,from_end}=搜索 / clear=清空",
        {"info", "tail", "read", "search", "clear"});
    dom("perf",
        "性能快照(#2247/perf-rpc + G-6 #3111): stats=fps双口径(presented/loop/"
        "lastFrameAge)+CPU分段stages+proc(cpu%/内存/gpuUtil/vram)+softbody步进"
        "+shaderGate+d3dCreates[13]+gpu(pass均值); help=字段清单。HTTP侧另有 "
        "/perf/gpu(pass计数聚合) /perf/locks(锁竞争) /perf/threads(逐线程CPU) "
        "/perf/wake(唤醒延迟) /perf/idle(空闲基线合成)",
        {"stats", "help"});
    dom("debug",
        "debug-server运行控制(=F5热键同语义): status / stop / start{port?}"
        "(start自动开启日志文件)",
        {"status", "stop", "start"});
    dom("llm",
        "大模型AI助手(agent循环驱动fcc): chat{prompt}=发起任务 / status=运行"
        "状态+事件日志 / stop=取消 / clear=清会话 / config{url?,model?,api_key?,"
        "vision?,reasoning?}=配置",
        {"chat", "status", "stop", "clear", "config"});
    dom("cursor",
        "#2299 十字定位光标(大模型精准定位; 坐标=图片像素左上原点, "
        "同overlay/editor.draw): show{color?:[r,g,b,a],invert?,line_w?,"
        "half_len?}显示+样式 / hide{} / set{x,y}移动 / move{dx,dy}相对移动 "
        "/ get{}读位置(含img_w/img_h/scale)",
        {"show", "hide", "set", "move", "get"});
    dom("net",
        "TCP/WebSocket网络(TCP+WS客户端/TCP服务端; 联机游戏/实时流底座): "
        "connect={host,port,proto=tcp|ws}或{url=ws://h[:p]/path,timeout_ms?}"
        "异步握手(poll取connect/error事件) / listen={port,backlog?}TCP服务端"
        "(accept事件自动入池) / send={id,data|data_b64,binary?}(WS帧/TCP字节)"
        " / poll={id?,max?}取走事件(connect/accept/message/close/error) / "
        "close={id}(<=0全部) / status={id?}连接清单。WS: RFC6455(mask/分片/"
        "ping-pong/close回执, 消息≤16MB); TCP字节流每recv块=一事件(b64)",
        {"connect", "listen", "send", "poll", "close", "status"});
    dom("hotreload",
        "热重载/Shader编译状态查询(#2077): status→{watcher_live,"
        "gl_thread_live,in_flight(进行中周期数),last{label,ok,done_at},"
        "shader{hits,misses,errors,last_error}}(DX域统计=HLSL DXBC磁盘缓存)。"
        "lua事件总线可订阅: fcc.events.on('hot_reload',fn)每周期完成"
        "{label,ok,error} — 扩展可据此做'shader就绪前2D兜底/就绪后切3D'",
        {"status"});
    dom("plugin",
        "插件枚举与插件API调用(#9647): list=已加载插件清单{name,description,"
        "category,version,dll,initialized} / rpc_domains=插件注册的扩展RPC"
        "域清单{domain,plugin}(lua扩展fcc.rpc_register注册的域即在此) / "
        "call={domain,op,args?}定向调用插件API(只查插件注册表, 区别于"
        "/rpc/<domain>/<op>的内建域优先)",
        {"list", "rpc_domains", "call"});
    dom("ocean",
        "海洋调试(#2218): wireframe={on?=切换}海洋grid mesh线框显示 / "
        "info=参数+派生(有效波高/陡度增益)+网格+级联状态快照 / "
        "grid_export={dir?,raw?,sample?}=导出grid数据: FFT位移/法线图回读"
        "(f32 raw+PGM高度预览)+级联参数+网格结构+CPU复刻VS链按环采样诊断"
        "(软钳触发率/阈值带/雅可比翻折率)",
        {"wireframe", "info", "grid_export"});
    dom("ripples",
        "#2527 涟漪注入链路统计: stats=实际触发水波数量/速率(try尝试/"
        "pass通过/envFull环境池拒/oceanRej海洋地平线拒/injQ入队/maskDrop"
        "复核丢弃; rate=窗口速率连调两次差分; pool=低档48环境+12交互池"
        "占用; state=lowMode/res/renderSuppressed) / #2532 inject=诊断注入"
        "落点({u,v,count?,radiusPx?,strength?,sound?}; 需水面mask/水波emitter"
        "使frame()活跃; 无鼠标环境自动化验收)",
        {"stats", "inject"});
    h["rpc_domains"] = std::move(doms);

    // ---- lua API 概览(/lua 与 --host --lua 同一环境) ----
    h["lua_api"] = json::array({
        "fcc.action(name) / fcc.action_sync(name, timeoutMs) — UI动作",
        "fcc.rpc(domain, op, argsTable) — 通用RPC直通(全部域)",
        "fcc.plugins() / fcc.plugin_rpc_domains() — 插件枚举/插件RPC域清单",
        "fcc.env_get(name) / fcc.env_set(name, value) — Env读写",
        "fcc.actions() / fcc.config_get/set / fcc.show_toast / "
        "fcc.viewer_*() / fcc.video_*() / fcc.http_get/post",
        "fcc.exit() — 安全退出(配置落盘/资源回收)",
    });
    h["client"] =
        "fcc_cli.exe --host <ip:port> --lua \"<lua代码>\" — 远程单命令客户端"
        "(不开窗口, 打印结果即退出)";
    return h;
}

// ----------------------------------------------------------------------------
// (G-6 #3111) 性能基线端点 — /perf/gpu(pass聚合) /perf/locks(锁竞争度)
// /perf/threads(逐线程CPU) /perf/idle(空闲态合成基线) /perf/wake(唤醒延迟)
// 全部只读现有设施(gpuprof mark / lock_stats / GetProcessTimes), 不动主循环热区。
// ----------------------------------------------------------------------------
double perfWallSec() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

unsigned perfCoreCount() {
#ifdef _WIN32
    SYSTEM_INFO si = {};
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1;
#else
    return 1;
#endif
}

#ifdef _WIN32
struct CpuTimes {
    uint64_t kernelUs = 0;
    uint64_t userUs = 0;
};

// FILETIME(100ns) → µs
static uint64_t ftToUs(const FILETIME& ft) {
    ULARGE_INTEGER v;
    v.LowPart = ft.dwLowDateTime;
    v.HighPart = ft.dwHighDateTime;
    return v.QuadPart / 100ull;
}

bool readProcCpu(CpuTimes& t) {
    FILETIME c{}, e{}, k{}, u{};
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return false;
    t.kernelUs = ftToUs(k);
    t.userUs = ftToUs(u);
    return true;
}

bool readThreadCpu(HANDLE h, CpuTimes& t) {
    FILETIME c{}, e{}, k{}, u{};
    if (!GetThreadTimes(h, &c, &e, &k, &u)) return false;
    t.kernelUs = ftToUs(k);
    t.userUs = ftToUs(u);
    return true;
}

// 本进程逐线程 CPU 增量(windowMs 窗口) — 空闲态"谁在烧 CPU"归因
// (Sleep 轮询线程=§5-3 事件化的靶子, 此表即准入基线)
nlohmann::json sampleThreadCpu(int windowMs) {
    struct Entry {
        DWORD id;
        CpuTimes t0;
        uintptr_t start = 0;
        uint64_t exeOff = 0;      // fcc.exe 内偏移(可符号化); 非 exe 线程=0
        char module[80] = {};     // 起始地址所属模块名(驱动/运行库线程归因)
    };
    // 线程起始地址(NtQueryInformationThread, 无公开头声明) — 配合 fcc.map
    // 离线符号化, 把 CPU 归因落到具体函数(轮询循环/worker)
    // ⚠ 原型必须 5 参: (HANDLE, CLASS, PVOID, ULONG len, PULONG returnLength)
    //   漏掉第 5 参=内核向垃圾指针写返回长度 → 堆损坏 0xC0000374(#3111实测)
    typedef long(__stdcall* NtQueryInfoThread)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    NtQueryInfoThread ntq = (NtQueryInfoThread)GetProcAddress(
        GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
    const uintptr_t modBase = (uintptr_t)GetModuleHandle(nullptr);
    std::vector<Entry> entries;
    const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te = {};
        te.dwSize = sizeof(te);
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID != pid) continue;      // 只统计本进程
                if (te.th32ThreadID == GetCurrentThreadId()) continue;  // 跳过本HTTP连接线程
                HANDLE h = OpenThread(THREAD_QUERY_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION,
                                      FALSE, te.th32ThreadID);
                if (!h) continue;
                Entry e{te.th32ThreadID, {}, {}, {}, {}};
                if (readThreadCpu(h, e.t0)) {
                    if (ntq) {
                        uintptr_t sa = 0;
                        ULONG retLen = 0;
                        // ThreadQuerySetWin32StartAddress 需 THREAD_QUERY_INFORMATION(非 limited)
                        if (ntq(h, 9 /*ThreadQuerySetWin32StartAddress*/, &sa, sizeof(sa), &retLen) == 0 &&
                            sa != 0) {
                            e.start = sa;
                            // 归属模块: exe→可符号化偏移; 其它DLL→模块名(驱动线程归因)
                            HMODULE hm = nullptr;
                            if (GetModuleHandleExW(
                                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    (LPCWSTR)sa, &hm) &&
                                hm) {
                                if ((uintptr_t)hm == modBase) {
                                    e.exeOff = (uint64_t)(sa - modBase);
                                } else {
                                    GetModuleBaseNameA(GetCurrentProcess(), hm,
                                                       e.module,
                                                       (DWORD)sizeof(e.module));
                                }
                            }
                        }
                    }
                    entries.push_back(e);
                }
                CloseHandle(h);
            } while (Thread32Next(snap, &te));
        }
        CloseHandle(snap);
    }
    const double w0 = perfWallSec();
    std::this_thread::sleep_for(std::chrono::milliseconds(windowMs));
    const double w1 = perfWallSec();

    nlohmann::json threads = nlohmann::json::array();
    uint64_t sumUs = 0;
    for (const Entry& e : entries) {
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, e.id);
        if (!h) continue;
        CpuTimes t1{};
        const bool ok = readThreadCpu(h, t1);
        CloseHandle(h);
        if (!ok) continue;
        const double us = double(t1.kernelUs + t1.userUs - e.t0.kernelUs - e.t0.userUs);
        sumUs += (uint64_t)us;
        const double wallUs = (w1 - w0) * 1e6;
        threads.push_back({{"tid", e.id},
                           {"role", e.id == fcc::mainThreadWinId() ? "main" : "worker"},
                           {"cpuUs", us},
                           {"cpuPctCore", wallUs > 0 ? us / wallUs * 100.0 : 0.0},
                           // fcc.exe 内偏移(离线 fcc.map 符号化); 非exe线程带模块名
                           {"module", e.exeOff ? "fcc.exe" : std::string(e.module)},
                           {"exeOffset", e.exeOff},
                           {"startAddr", (uint64_t)e.start}});
    }
    std::sort(threads.begin(), threads.end(),
              [](const nlohmann::json& a, const nlohmann::json& b) {
                  return a.value("cpuUs", 0.0) > b.value("cpuUs", 0.0);
              });
    nlohmann::json out;
    out["windowMs"] = windowMs;
    out["threadCount"] = threads.size();
    out["sumCpuUs"] = sumUs;
    out["moduleBase"] = (uint64_t)modBase;   // 诊断: 偏移换算基准
    out["ntqOk"] = ntq != nullptr;           // 诊断: ntdll!NtQueryInformationThread 可用性
    out["top"] = std::move(threads);
    return out;
}
#endif

// 锁竞争快照与差分(lock_stats) — 竞争度=blocked/acquires + 等待时长分布
nlohmann::json takeLockSnapshotJson() {
    nlohmann::json arr = nlohmann::json::array();
    for (const lockstats::Entry& e : lockstats::entries()) {
        arr.push_back({{"name", e.name},
                       {"acquires", e.c->acquires.load(std::memory_order_relaxed)},
                       {"blocked", e.c->blocked.load(std::memory_order_relaxed)},
                       {"waitUs", e.c->waitUs.load(std::memory_order_relaxed)},
                       {"maxWaitUs", e.c->maxWaitUs.load(std::memory_order_relaxed)},
                       {"holdUs", e.c->holdUs.load(std::memory_order_relaxed)},
                       {"maxHoldUs", e.c->maxHoldUs.load(std::memory_order_relaxed)},
                       {"tryFails", e.c->tryFails.load(std::memory_order_relaxed)}});
    }
    return arr;
}

nlohmann::json lockDelta(const nlohmann::json& a, const nlohmann::json& b,
                         double seconds) {
    nlohmann::json out = nlohmann::json::array();
    for (size_t i = 0; i < a.size() && i < b.size(); i++) {
        const auto da = a[i].value("acquires", uint64_t(0)) - b[i].value("acquires", uint64_t(0));
        const auto db = a[i].value("blocked", uint64_t(0)) - b[i].value("blocked", uint64_t(0));
        const auto dw = a[i].value("waitUs", uint64_t(0)) - b[i].value("waitUs", uint64_t(0));
        out.push_back({{"name", b[i]["name"]},
                       {"acquires", da},
                       {"blocked", db},
                       {"contendedPct", da > 0 ? double(db) / double(da) * 100.0 : 0.0},
                       {"waitUs", dw},
                       {"avgWaitUs", db > 0 ? double(dw) / double(db) : 0.0},
                       {"maxWaitUs", a[i].value("maxWaitUs", uint64_t(0))},
                       {"holdUs", a[i].value("holdUs", uint64_t(0)) - b[i].value("holdUs", uint64_t(0))},
                       {"maxHoldUs", a[i].value("maxHoldUs", uint64_t(0))},
                       {"tryFails", a[i].value("tryFails", uint64_t(0)) - b[i].value("tryFails", uint64_t(0))},
                       {"acquiresPerSec", seconds > 0 ? double(da) / seconds : 0.0}});
    }
    return out;
}

nlohmann::json latencyStats(const std::vector<double>& v) {
    nlohmann::json s;
    if (v.empty()) {
        s["n"] = 0;
        return s;
    }
    std::vector<double> sorted = v;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0.0;
    for (double x : v) sum += x;
    auto pct = [&](double p) {
        size_t idx = size_t(p * (sorted.size() - 1) + 0.5);
        return sorted[idx < sorted.size() ? idx : sorted.size() - 1];
    };
    s["n"] = v.size();
    s["minMs"] = sorted.front();
    s["p50Ms"] = pct(0.5);
    s["p95Ms"] = pct(0.95);
    s["maxMs"] = sorted.back();
    s["avgMs"] = sum / double(v.size());
    return s;
}

// 唤醒延迟探针: 空闲休眠期投递事件 → 测主循环下一次消费该事件的耗时
//   source "sync":       mainThreadSync 空任务(队列投递=主循环 pump 消费)
//   source "screenshot": debugServerCaptureFrame(抓取请求=休眠门唤醒项, 等首帧 tick)
nlohmann::json runWakeProbes(const std::string& source, int n, int timeoutMs) {
    std::vector<double> lat;
    int timeouts = 0;
    for (int i = 0; i < n; i++) {
        const double t0 = perfWallSec();
        bool ok = false;
        if (source == "sync") {
            int r = fcc::mainThreadSync<int>([] { return 1; }, 0, timeoutMs);
            ok = r == 1;
        } else if (source == "screenshot") {
            std::vector<uint8_t> img;
            int w = 0, h = 0;
            ok = debugServerCaptureFrame(0, 0, 32, 32, false, &img, &w, &h);
        } else {
            return {{"error", "unknown source (sync|screenshot)"}};
        }
        const double ms = (perfWallSec() - t0) * 1000.0;
        if (!ok) timeouts++;
        else lat.push_back(ms);
    }
    nlohmann::json out;
    out["source"] = source;
    out["timeouts"] = timeouts;
    out["latency"] = latencyStats(lat);
    return out;
}

// 空闲态合成基线(G-6): CPU% + pass 计数 + 锁竞争 + 唤醒延迟 + 帧节拍
// mask 位段(可组合, 便于分段采集/诊断): 1=cpu 2=threads 4=locks 8=gpu 16=frame 32=wake
nlohmann::json buildIdleBaseline(int seconds, int mask) {
    nlohmann::json out;
    out["version"] = std::string(FCC_VERSION_STR);
#ifdef _WIN32
    out["pid"] = (uint64_t)GetCurrentProcessId();
#endif
    out["cores"] = perfCoreCount();
    out["sampleSec"] = seconds;
    out["mask"] = mask;

#ifdef _WIN32
    CpuTimes c0{}, c1{};
    const bool cpuOk = (mask & 1) ? readProcCpu(c0) : false;
#endif
    const double w0 = perfWallSec();
    const nlohmann::json locks0 = (mask & 4) ? takeLockSnapshotJson()
                                             : nlohmann::json::array();

    std::this_thread::sleep_for(std::chrono::seconds(seconds));

    const double w1 = perfWallSec();
#ifdef _WIN32
    if (cpuOk && readProcCpu(c1)) {
        const double deltaUs = double(c1.kernelUs + c1.userUs - c0.kernelUs - c0.userUs);
        const double wallUs = (w1 - w0) * 1e6;
        out["procCpu"] = {{"valid", true},
                          {"cpuUs", deltaUs},
                          // 全机口径(任务管理器: /cores) 与单核口径(100%=一个核满载)
                          {"cpuPctWholeMachine",
                           wallUs > 0 ? deltaUs / wallUs / double(perfCoreCount()) * 100.0 : 0.0},
                          {"cpuPctOneCore", wallUs > 0 ? deltaUs / wallUs * 100.0 : 0.0}};
    } else {
        out["procCpu"] = {{"valid", false}};
    }
    if (mask & 2) out["threads"] = sampleThreadCpu(1000);
#endif
    if (mask & 4) {
        const nlohmann::json locks1 = takeLockSnapshotJson();
        out["locks"] = lockDelta(locks1, locks0, w1 - w0);
    }

    if (mask & 8) {
        gpuprof::WindowSnapshot gw;
        gpuprof::getWindowSnapshot(gw);
        nlohmann::json passes = nlohmann::json::array();
        for (const auto& p : gw.passes) {
            passes.push_back({{"label", p.label},
                              {"ms", p.avgMs},
                              {"hits", p.hits},
                              {"hitsPerSec", gw.windowSec > 0 ? double(p.hits) / gw.windowSec : 0.0}});
        }
        out["gpu"] = {{"totalMs", gw.totalMs},
                      {"frames", gw.frames},
                      {"windowSec", gw.windowSec},
                      {"ageSec", gw.ageSec},
                      {"idleNoRender", gw.ageSec > 1.0},
                      {"passes", std::move(passes)}};
    }

    if (mask & 16) {
        out["frame"] = {{"presentedFps", dx11GetPresentedFps()},
                        {"loopFps", dx11GetLoopFps()},
                        {"lastFrameAgeSec", dx11GetLastFrameAge()}};
    }

    if (mask & 32) {
        out["wake"] = {{"sync", runWakeProbes("sync", 20, 2000)},
                       {"screenshot", runWakeProbes("screenshot", 8, 2500)}};
    }
    return out;
}

// ----------------------------------------------------------------------------
// 连接处理
// ----------------------------------------------------------------------------
void handleClientImpl(SOCKET client) {
    struct Guard {
        ~Guard() {
            closesocket(client);
            s_active--;
        }
        SOCKET client;
    } guard{client};

    // 读请求头(直到 \r\n\r\n)
    std::string req;
    char tmp[8192];
    size_t headerEnd = std::string::npos;
    while (req.size() < kMaxBody + 65536) {
        int n = recv(client, tmp, sizeof(tmp), 0);
        if (n <= 0) return;
        req.append(tmp, (size_t)n);
        headerEnd = req.find("\r\n\r\n");
        if (headerEnd != std::string::npos) break;
    }
    if (headerEnd == std::string::npos) {
        sendJson(client, 400, {{"error", "no http header terminator"}});
        return;
    }

    // 请求行: METHOD PATH?QUERY HTTP/1.1
    std::string headerBlock = req.substr(0, headerEnd);
    size_t lineEnd = headerBlock.find("\r\n");
    std::string requestLine =
        lineEnd != std::string::npos ? headerBlock.substr(0, lineEnd)
                                     : headerBlock;
    char method[16] = {}, rawTarget[8192] = {};
    if (sscanf_s(requestLine.c_str(), "%15s %8191s", method,
                 (unsigned)sizeof(method), rawTarget,
                 (unsigned)sizeof(rawTarget)) != 2) {
        sendJson(client, 400, {{"error", "malformed request line"}});
        return;
    }
    std::string target = urlDecode(rawTarget);

    // Content-Length → body
    size_t contentLen = 0;
    {
        const char* cl = strstr(headerBlock.c_str(), "Content-Length:");
        if (!cl) cl = strstr(headerBlock.c_str(), "content-length:");
        if (cl) contentLen = (size_t)atoll(cl + 15);
        if (contentLen > kMaxBody) {
            sendJson(client, 400, {{"error", "body too large"}});
            return;
        }
    }
    std::string body = req.substr(headerEnd + 4);
    while (body.size() < contentLen) {
        int n = recv(client, tmp,
                     (int)(sizeof(tmp) < contentLen - body.size()
                               ? sizeof(tmp)
                               : contentLen - body.size()),
                     0);
        if (n <= 0) break;
        body.append(tmp, (size_t)n);
    }
    body.resize(std::min(body.size(), contentLen));

    // 拆 path / query
    std::string path = target, query;
    size_t qpos = target.find('?');
    if (qpos != std::string::npos) {
        path = target.substr(0, qpos);
        query = target.substr(qpos + 1);
    }
    auto queryParam = [&query](const char* key) -> std::string {
        // 键匹配要求位于开头或'&'之后(裸find("h=")会被"path="等键子串劫持)
        std::string k = std::string(key) + "=";
        size_t p = 0;
        while ((p = query.find(k, p)) != std::string::npos) {
            if (p == 0 || query[p - 1] == '&') {
                size_t s = p + k.size();
                size_t e = query.find('&', s);
                return urlDecode(query.substr(s, e == std::string::npos
                                                        ? std::string::npos
                                                        : e - s));
            }
            ++p;
        }
        return {};
    };
    bool isGet = !strcmp(method, "GET");
    bool isPost = !strcmp(method, "POST");

    dbgPrint("[debug-server] %s %s (%zu body)\n", method, path.c_str(),
             body.size());

    // ---- 路由 ----
    // /help — 所有接口+说明; GET / 无参数默认返回帮助。
    // (浏览器/客户端零知识冷启动即可自发现全部能力)
    if (path == "/help" || (isGet && path == "/")) {
        sendJson(client, 200, buildHelpJson(),
                 queryParam("pretty") == "1");
        return;
    }
    // UI动作编程调用 — GET /actions 列出全部可调用动作(内置keybind +
    // 插件注册); POST /action/<name> 同步触发(主线程执行完成后返回, 自动化
    // 测试友好)。动作语义=键盘keybind action, 覆盖所有模式所有UI功能。
    if (isGet && path == "/actions") {
        const char* result = fccRpcDispatch("ui", "actions", "{}");
        nlohmann::json out = nlohmann::json::parse(result ? result : "{}",
                                                   nullptr, false);
        if (out.is_discarded()) out = {{"error", "invalid rpc result"}};
        sendJson(client, 200, out);
        return;
    }
    if (isPost && path.rfind("/action/", 0) == 0) {
        std::string action = path.substr(8);
        if (action.empty()) {
            sendJson(client, 400, {{"error", "expected /action/<name>"}});
            return;
        }
        nlohmann::json args = {{"action", action}};
        const char* result = fccRpcDispatch("ui", "trigger_sync", args.dump().c_str());
        nlohmann::json out = nlohmann::json::parse(result ? result : "{}",
                                                   nullptr, false);
        if (out.is_discarded()) out = {{"error", "invalid rpc result"}};
        bool ok = out.contains("ok") && out["ok"].is_boolean() &&
                  out["ok"].get<bool>();
        sendJson(client, ok ? 200 : 400, out);
        return;
    }
    if (isGet && path == "/health") {
        nlohmann::json h;
        h["status"] = "ok";
        h["version"] = std::string(FCC_VERSION_STR);
        h["app"] = Env::instance().dumpJson("app.");
        sendJson(client, 200, h);
        return;
    }
    // ── (G-6 #3111) 性能度量端点 — 只读现有设施, 不动主循环热区 ──
    // GET /perf/gpu → gpuprof pass 级聚合(均值ms + 执行帧计数 + 窗口新鲜度)
    if (isGet && path == "/perf/gpu") {
        try {
            gpuprof::WindowSnapshot gw;
            gpuprof::getWindowSnapshot(gw);
            nlohmann::json passes = nlohmann::json::array();
            for (const auto& p : gw.passes) {
                passes.push_back({{"label", p.label},
                                  {"ms", p.avgMs},
                                  {"hits", p.hits},
                                  {"hitsPerSec",
                                   gw.windowSec > 0 ? double(p.hits) / gw.windowSec : 0.0}});
            }
            nlohmann::json out;
            out["totalMs"] = gw.totalMs;
            out["frames"] = gw.frames;
            out["windowSec"] = gw.windowSec;
            out["ageSec"] = gw.ageSec;
            out["idleNoRender"] = gw.ageSec > 1.0;
            out["passes"] = std::move(passes);
            sendJson(client, 200, out);
        } catch (const std::exception& e) {
            sendJson(client, 500, {{"error", std::string("perf/gpu: ") + e.what()}});
        } catch (...) {
            sendJson(client, 500, {{"error", "perf/gpu失败"}});
        }
        return;
    }
    // GET /perf/locks[?reset=1] → 锁竞争度快照(lock_stats 计时); reset=1 清零后重采
    if (isGet && path == "/perf/locks") {
        try {
            nlohmann::json out;
            const bool doReset = queryParam("reset") == "1";
            if (doReset) {
                lockstats::resetAll();
                std::this_thread::sleep_for(std::chrono::milliseconds(
                    (int)std::max(0L, strtol(queryParam("window_ms").c_str(), nullptr, 10))));
            }
            out["locks"] = takeLockSnapshotJson();
            out["reset"] = doReset;
            sendJson(client, 200, out);
        } catch (const std::exception& e) {
            sendJson(client, 500, {{"error", std::string("perf/locks: ") + e.what()}});
        } catch (...) {
            sendJson(client, 500, {{"error", "perf/locks失败"}});
        }
        return;
    }
    // GET /perf/threads?sample_ms=1000 → 逐线程 CPU 增量(空闲态"谁在烧CPU"归因)
    if (isGet && path == "/perf/threads") {
        try {
            long ms = strtol(queryParam("sample_ms").c_str(), nullptr, 10);
            if (ms <= 0) ms = 1000;
            if (ms > 5000) ms = 5000;
#ifdef _WIN32
            sendJson(client, 200, sampleThreadCpu((int)ms));
#else
            sendJson(client, 200, {{"error", "threads 仅 Windows"}});
#endif
        } catch (const std::exception& e) {
            sendJson(client, 500, {{"error", std::string("perf/threads: ") + e.what()}});
        } catch (...) {
            sendJson(client, 500, {{"error", "perf/threads失败"}});
        }
        return;
    }
    // GET /perf/wake?source=sync|screenshot&n=20 → 唤醒延迟探针(空闲休眠→首帧消费)
    if ((isGet || isPost) && path == "/perf/wake") {
        try {
            std::string src = queryParam("source");
            if (src.empty()) src = "sync";
            long n = strtol(queryParam("n").c_str(), nullptr, 10);
            if (n <= 0) n = 20;
            if (n > 100) n = 100;
            sendJson(client, 200, runWakeProbes(src, (int)n, 2500));
        } catch (const std::exception& e) {
            sendJson(client, 500, {{"error", std::string("perf/wake: ") + e.what()}});
        } catch (...) {
            sendJson(client, 500, {{"error", "perf/wake失败"}});
        }
        return;
    }
    // GET /perf/idle[?seconds=10&mask=63] → 空闲态合成基线(G-6): CPU%/逐线程/锁竞争/
    // gpuprof pass 计数/唤醒延迟/帧节拍, 一次请求全量取数(供 temp/ 基线报告);
    // mask 位段可分段采集: 1=cpu 2=threads 4=locks 8=gpu 16=frame 32=wake
    if (isGet && path == "/perf/idle") {
        try {
            long sec = strtol(queryParam("seconds").c_str(), nullptr, 10);
            if (sec <= 0) sec = 10;
            if (sec > 30) sec = 30;
            long mask = strtol(queryParam("mask").c_str(), nullptr, 10);
            if (mask <= 0 || mask > 63) mask = 63;
            sendJson(client, 200, buildIdleBaseline((int)sec, (int)mask));
        } catch (const std::exception& e) {
            sendJson(client, 500, {{"error", std::string("perf/idle: ") + e.what()}});
        } catch (...) {
            sendJson(client, 500, {{"error", "perf/idle失败"}});
        }
        return;
    }

    // GET /perf/env[?n=200] — env 读路径微基准(#3190 refine2 §4项14 前后对比
    // 度量设施): simple=config.display.preload_count(表区简单键)×n 计时;
    // fallback=config.llm.api_key(退全量快照键)×min(n,20) 计时;
    // dumpConfig=dumpJson("config.")×5 计时。只输出耗时统计, 不回显字段值
    // (api_key 解密后为敏感明文, 绝不入响应)。
    if (isGet && path == "/perf/env") {
        try {
            long n = strtol(queryParam("n").c_str(), nullptr, 10);
            if (n <= 0) n = 200;
            if (n > 20000) n = 20000;
            auto loopUs = [](const char* name, long iters) {
                auto t0 = std::chrono::steady_clock::now();
                Env::JsonRef v;
                long hits = 0;
                for (long i = 0; i < iters; i++)
                    if (Env::instance().getJson(name, v)) ++hits;
                auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                return nlohmann::json{{"iters", iters}, {"hits", hits},
                                      {"totalUs", us},
                                      {"avgUs", iters ? (double)us / iters : 0.0}};
            };
            nlohmann::json j;
            j["simple"] = loopUs("config.display.preload_count", n);
            j["fallback"] = loopUs("config.llm.api_key", (std::min)(n, 20L));
            auto d0 = std::chrono::steady_clock::now();
            int dumps = 5;
            size_t keys = 0;
            for (int i = 0; i < dumps; i++)
                keys = Env::instance().dumpJson("config.").size();
            auto dms = std::chrono::duration_cast<
                std::chrono::duration<double, std::milli>>(
                std::chrono::steady_clock::now() - d0).count();
            j["dumpConfig"] = {{"dumps", dumps}, {"keys", keys},
                               {"totalMs", dms}, {"avgMs", dms / dumps}};
            j["fieldCount"] = Env::instance().fieldCount();
            sendJson(client, 200, j);
        } catch (const std::exception& e) {
            sendJson(client, 500, {{"error", std::string("perf/env: ") + e.what()}});
        } catch (...) {
            sendJson(client, 500, {{"error", "perf/env失败"}});
        }
        return;
    }
    // 序16: GET /wake — 唤醒源注册表审计（全部源+最近判据实时求值+命中计数）。
    // missingCategories≠0 = 必备唤醒类别未注册（结构性漏项，历史 #2678/#13683）。
    if (isGet && path == "/wake") {
        nlohmann::json w;
        if (debugServerWakeSnapshot(&w)) sendJson(client, 200, w);
        else sendJson(client, 500, nlohmann::json{{"error", "wake snapshot failed"}});
        return;
    }
    // ── (#2220) 输入命中测试查询 — 纯查询零副作用(不动鼠标/不发事件) ──
    // GET /input_hittest?x=&y= → 屏幕坐标处的 OS 级窗口命中与交互区域判定。
    // 用途: 验证 ULW 层窗口逐像素 alpha 命中(快速渲染模式)与交互区域一致性;
    // onOurWindow=false 的点 = 点击会被路由到下层窗口(穿透)。
    // 查询整体路由主线程(mainThreadSync): s_interactiveRgn 每帧 Delete/重建,
    // 异线程直接 PtInRegion 会撞悬垂句柄。
    if (isGet && path == "/input_hittest") {
        long x = strtol(queryParam("x").c_str(), nullptr, 10);
        long y = strtol(queryParam("y").c_str(), nullptr, 10);
        struct HitR { bool onOur, inter; LONG cx, cy; uintptr_t at; };
        auto r = fcc::mainThreadSync<HitR>(
            [x, y]() {
                POINT pt = { (LONG)x, (LONG)y };
                HWND at = WindowFromPoint(pt);
                HWND self = g_hwnd;
                POINT cl = pt;
                if (self) ScreenToClient(self, &cl);
                return HitR{ at == self && self != nullptr,
                             fccIsPointInteractive((int)x, (int)y),
                             cl.x, cl.y, (uintptr_t)at };
            },
            HitR{ false, false, 0, 0, 0 }, 5000);
        nlohmann::json h;
        h["x"] = x;
        h["y"] = y;
        h["client"] = { {"x", r.cx}, {"y", r.cy} };
        h["onOurWindow"] = r.onOur;
        h["interactive"] = r.inter;
        h["hwndAtPoint"] = r.at;
        h["hwndSelf"] = (uintptr_t)g_hwnd;
        sendJson(client, 200, h);
        return;
    }
    // ── (#2410) 合成 ImGui 输入 — 远程自动化测试 UI 交互 ──
    // POST /input body={"type":"mouse_move","x":2377,"y":1356}
    //              {"type":"mouse_down"|"mouse_up","button":0}
    //              {"type":"mouse_wheel","wx":0,"wy":0}
    //              {"type":"key_down"|"key_up","key":"ctrl|shift|alt|space|a-z"}
    // 直接投递 ImGui io 事件(主线程执行, 事件下一帧 NewFrame 生效):
    // 绕过 Win32 消息链 — 伪造 WM_MOUSEMOVE 会被 TrackMouseEvent 的
    // WM_MOUSELEAVE(真实光标不在窗口)立即清除, 消息注入不可用。
    // 不动真实鼠标/键盘(不打扰机主)。key事件注入修饰键供自动化测试
    // (如编辑器Ctrl+线框编辑的像素变形路径)。
    if (isPost && path == "/input") {
        nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
        if (j.is_discarded() || !j.contains("type") ||
            !j["type"].is_string()) {
            sendJson(client, 400, {{"error", "expected {type:mouse_move|"
                                              "mouse_down|mouse_up|"
                                              "mouse_wheel|key_down|key_up, "
                                              "x,y|button|wx,wy|key}"}});
            return;
        }
        std::string type = j["type"].get<std::string>();
        float x = j.value("x", 0.0f), y = j.value("y", 0.0f);
        int button = j.value("button", 0);
        float wx = j.value("wx", 0.0f), wy = j.value("wy", 0.0f);
        std::string key = j.value("key", "");
        struct InR { bool ok; std::string err; };
        auto r = fcc::mainThreadSync<InR>(
            [type, x, y, button, wx, wy, key]() {
                ImGuiIO& io = ImGui::GetIO();
                if (type == "mouse_move") {
                    io.AddMousePosEvent(x, y);
                } else if (type == "mouse_down") {
                    io.AddMouseButtonEvent(button, true);
                } else if (type == "mouse_up") {
                    io.AddMouseButtonEvent(button, false);
                } else if (type == "mouse_wheel") {
                    io.AddMouseWheelEvent(wx, wy);
                } else if (type == "key_down" || type == "key_up") {
                    ImGuiKey ik = ImGuiKey_None;
                    if (key == "ctrl" || key == "control") ik = ImGuiMod_Ctrl;
                    else if (key == "shift") ik = ImGuiMod_Shift;
                    else if (key == "alt") ik = ImGuiMod_Alt;
                    else if (key == "space") ik = ImGuiKey_Space;
                    else if (key.size() == 1 && key[0] >= 'a' && key[0] <= 'z')
                        ik = (ImGuiKey)(ImGuiKey_A + (key[0] - 'a'));
                    if (ik == ImGuiKey_None)
                        return InR{false, "unknown key: " + key};
                    io.AddKeyEvent(ik, type == "key_down");
                } else {
                    return InR{false, "unknown type: " + type};
                }
                return InR{true, ""};
            },
            InR{false, "main thread timeout"}, 5000);
        if (!r.ok) {
            sendJson(client, 400, {{"ok", false}, {"error", r.err}});
            return;
        }
        sendJson(client, 200, {{"ok", true}, {"type", type}});
        return;
    }
    // ---- /log* — 统一日志查询(HTTP便捷端点, 与 rpc log域同实现) ----
    if (path.rfind("/log", 0) == 0) {
        nlohmann::json args = nlohmann::json::object();
        const char* logOp = "info";
        if (path == "/log/tail") {
            logOp = "tail";
            int n = atoi(queryParam("n").c_str());
            if (n > 0) args["n"] = n;
        } else if (path == "/log/read") {
            logOp = "read";
            long long from = atoll(queryParam("from").c_str());
            int n = atoi(queryParam("n").c_str());
            if (from > 0) args["from"] = from;
            if (n > 0) args["n"] = n;
        } else if (path == "/log/search") {
            logOp = "search";
            args["q"] = queryParam("q");
            int lim = atoi(queryParam("limit").c_str());
            if (lim > 0) args["limit"] = lim;
            args["from_end"] = queryParam("from_end") != "0";
        } else if (path == "/log/clear") {
            if (!isPost) {
                sendJson(client, 400, {{"error", "use POST /log/clear"}});
                return;
            }
            logOp = "clear";
        } else if (path != "/log") {
            sendJson(client, 404, {{"error", "unknown log endpoint: " + path}});
            return;
        }
        const char* result = fccRpcDispatch("log", logOp, args.dump().c_str());
        nlohmann::json out = nlohmann::json::parse(result ? result : "{}",
                                                   nullptr, false);
        if (out.is_discarded()) out = {{"error", "invalid rpc result"}};
        sendJson(client, 200, out);
        return;
    }
    // 渲染帧区域抓取 — 只截fcc自渲染内容(图片/粒子/面板/
    // 设置窗口), 不碰屏幕DC。**无坐标参数时默认=图片显示区域(viewer.imgRect
    // 精确矩形, 含纸片)**; 带x/y/w/h截任意区域; 返回PNG(默认, image/png)或
    // ?fmt=bmp(24bpp兼容)。
    // (#2299) GET /original_image: 当前图片原图直出(不落盘中转)
    //   无参=原图字节直出(Content-Type按扩展名; 浏览器可直接看/下载)
    //   ?info=1=JSON元数据{path,w,h,bytes}(stb头探测, 不解码全文)
    //   ?max_dim=N=降采样PNG直出(走box降采样链)
    if (isGet && path == "/original_image") {
        std::string src = g_viewer.currentSource;
        if (src.empty()) {
            sendJson(client, 404, {{"error", "no image loaded"}});
            return;
        }
        std::wstring wsrc = fcc::utf8ToWide(src);
        std::error_code ec;
        if (!std::filesystem::exists(wsrc, ec)) {
            sendJson(client, 404,
                     {{"error", "source file not found"}, {"path", src}});
            return;
        }
        uintmax_t sz = std::filesystem::file_size(wsrc, ec);
        // 头探测宽高(stbi_info不解码像素; 64KB缓冲覆盖JPEG EXIF后的SOF段)
        int iw = 0, ih = 0, ic = 0;
        {
            std::ifstream f(wsrc, std::ios::binary);
            std::vector<uint8_t> head(65536, 0);
            f.read((char*)head.data(), head.size());
            size_t got = (size_t)f.gcount();
            if (got > 0) head.resize(got);
            stbi_info_from_memory(head.data(), (int)head.size(), &iw, &ih, &ic);
        }
        if (queryParam("info") == "1") {
            sendJson(client, 200,
                     {{"path", src},
                      {"w", iw},
                      {"h", ih},
                      {"bytes", (unsigned long long)(ec ? 0 : sz)}});
            return;
        }
        std::string md = queryParam("max_dim");
        if (!md.empty() && atoi(md.c_str()) > 0) {   // 降采样PNG直出
            int maxDim = atoi(md.c_str());
            if (maxDim < 16) maxDim = 16;
            if (maxDim > 8192) maxDim = 8192;
            std::string b64, err;
            int w2 = 0, h2 = 0;
            if (!debugServerImageFileToPngBase64(wsrc, maxDim, b64, &w2, &h2,
                                                 err)) {
                sendJson(client, 500, {{"error", "decode: " + err}});
                return;
            }
            std::vector<uint8_t> png = b64DecodeLocal(b64);
            char hdr[256];  // 容纳长扩展名/文件名, 防snprintf截断
            int hn = snprintf(hdr, sizeof(hdr),
                              "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\n"
                              "X-Image-W: %d\r\nX-Image-H: %d\r\n"
                              "Access-Control-Allow-Origin: *\r\n"
                              "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                              w2, h2, png.size());
            if (hn > 0) {
                sendAll(client, hdr, (size_t)hn);
                sendAll(client, (const char*)png.data(), png.size());
            }
            return;
        }
        // 原图字节直出
        std::ifstream f(wsrc, std::ios::binary);
        std::vector<char> bytes((size_t)(ec ? 0 : sz));
        if (!ec && sz > 0) f.read(bytes.data(), bytes.size());
        if (ec || bytes.empty() || f.bad()) {
            sendJson(client, 500, {{"error", "read failed"}});
            return;
        }
        std::string ext = src;
        {
            size_t dot = ext.find_last_of('.');
            ext = dot == std::string::npos ? "" : ext.substr(dot + 1);
            for (char& c : ext)
                if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        }
        const char* mime = ext == "png"  ? "image/png"
                           : ext == "jpg" || ext == "jpeg" ? "image/jpeg"
                           : ext == "bmp"  ? "image/bmp"
                           : ext == "gif"  ? "image/gif"
                           : ext == "webp" ? "image/webp"
                           : ext == "avif" ? "image/avif"
                                           : "application/octet-stream";
        char hdr[256];  // 实测header最长~216B, 192会snprintf截断致响应损坏(#2299)
        int hn = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
                          "X-Image-W: %d\r\nX-Image-H: %d\r\n"
                          "Content-Disposition: inline; filename=\"original."
                          "%s\"\r\n"
                          "Access-Control-Allow-Origin: *\r\n"
                          "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                          mime, iw, ih, ext.c_str(), bytes.size());
        if (hn > 0) {
            sendAll(client, hdr, (size_t)hn);
            sendAll(client, bytes.data(), bytes.size());
        }
        return;
    }

    // (#2219 风主令) ?layer=all|imgui: 抓 swapchain backbuffer 全帧
    // (**含 ImGui 全部UI层** — 默认 sceneTex 源不含 ImGui), 坐标=客户区像素。
    if (isGet && path == "/screenshot") {
        int x = atoi(queryParam("x").c_str());
        int y = atoi(queryParam("y").c_str());
        int w = atoi(queryParam("w").c_str());
        int h = atoi(queryParam("h").c_str());
        const std::string layer = queryParam("layer");
        const bool fullFrame = _stricmp(layer.c_str(), "all") == 0 ||
                               _stricmp(layer.c_str(), "imgui") == 0;
        const bool explicitRect = !queryParam("x").empty() ||
                                  !queryParam("y").empty() ||
                                  !queryParam("w").empty() ||
                                  !queryParam("h").empty();
        // #2272 默认=viewer.imgRect图像显示区域精确裁剪(含layer=all含UI层
        // 模式 — 全帧默认只截出图像区, 不再输出窗口外黑边)
        if (!explicitRect) {
            Env::JsonRef r;
            if (Env::instance().getJson("viewer.imgRect", r) && r.is_array() &&
                r.size() >= 4 && r[0].is_number() && r[2].get<double>() > 1) {
                x = (int)r[0].get<double>();
                y = (int)r[1].get<double>();
                w = (int)r[2].get<double>();
                h = (int)r[3].get<double>();
            }
        }
        const bool asBmp = _stricmp(queryParam("fmt").c_str(), "bmp") == 0;
        std::vector<uint8_t> img;
        int ow = 0, oh = 0;
        if (!debugServerCaptureFrame(x, y, w, h, asBmp, &img, &ow, &oh,
                                     fullFrame)) {
            sendJson(client, 503,
                     {{"error", "capture failed (render not ready / timeout / "
                                "concurrent capture in progress)"}});
            return;
        }
        char hdr[160];
        int hn = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 200 OK\r\n"
                          "Content-Type: image/%s\r\n"
                          "X-Capture-W: %d\r\n"
                          "X-Capture-H: %d\r\n"
                          "Access-Control-Allow-Origin: *\r\n"
                          "Content-Length: %zu\r\n"
                          "Connection: close\r\n\r\n",
                          asBmp ? "bmp" : "png", ow, oh, img.size());
        if (hn > 0) {
            sendAll(client, hdr, (size_t)hn);
            sendAll(client, (const char*)img.data(), img.size());
        }
        return;
    }
    // 全屏粒子(FS)层区域抓取 — FS渲染在独立全屏RT+DComp合成
    // 呈现, 不进主swapchain后备缓冲 → /screenshot 抓不到; 本端点直读FS渲染
    // 回读缓冲(最近一帧, seqlock快照)。参数语义与/screenshot一致(渲染分辨率
    // 像素; w/h=0→右/下满幅)。默认PNG; ?fmt=bmp 24bpp兼容。
    if (isGet && path == "/fs_screenshot") {
        int x = atoi(queryParam("x").c_str());
        int y = atoi(queryParam("y").c_str());
        int w = atoi(queryParam("w").c_str());
        int h = atoi(queryParam("h").c_str());
        const bool asBmp = _stricmp(queryParam("fmt").c_str(), "bmp") == 0;
        std::vector<uint8_t> rgba;
        int fw = 0, fh = 0;
        if (!debugServerFsFrameSnapshot(rgba, fw, fh, x, y, w, h)) {
            sendJson(client, 503,
                     {{"error", "fs capture failed (no fullscreen-particle "
                                "frame yet)"}});
            return;
        }
        std::vector<uint8_t> img;
        if (!(asBmp ? encodeBmpFromRgba(rgba, fw, fh, &img)
                    : encodePngFromRgba(rgba, fw, fh, &img))) {
            sendJson(client, 500, {{"error", "encode failed"}});
            return;
        }
        char hdr[160];
        int hn = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 200 OK\r\n"
                          "Content-Type: image/%s\r\n"
                          "X-Capture-W: %d\r\n"
                          "X-Capture-H: %d\r\n"
                          "Access-Control-Allow-Origin: *\r\n"
                          "Content-Length: %zu\r\n"
                          "Connection: close\r\n\r\n",
                          asBmp ? "bmp" : "png", fw, fh, img.size());
        if (hn > 0) {
            sendAll(client, hdr, (size_t)hn);
            sendAll(client, (const char*)img.data(), img.size());
        }
        return;
    }
    // ── (#2219 风主令) ImGui 窗口列举 ────────────────────────────────────
    // GET/POST /ui_windows → JSON {windows:[{name,full_name,pos,size,
    // visible,collapsed},...]} — 渲染线程下一帧快照(≤1帧延迟)。
    if (path == "/ui_windows") {
        nlohmann::json out;
        std::string err;
        if (!debugServerUiWindows(&out, err)) {
            sendJson(client, 503, {{"error", err}});
            return;
        }
        sendJson(client, 200, {{"windows", out}});
        return;
    }
    // ── (#2219 风主令) 截取指定 ImGui 窗口内容 → PNG/BMP 直出 ─────────────
    // GET /window_screenshot?name=<显示名|全名|前缀>[&fmt=bmp] — 窗口矩形
    // (含标题栏)从 backbuffer 全帧裁剪; 坐标=客户区像素。
    if (isGet && path == "/window_screenshot") {
        const std::string name = queryParam("name");
        if (name.empty()) {
            sendJson(client, 400,
                     {{"error",
                       "expected ?name=<window title> (GET /ui_windows "
                       "lists all)"}});
            return;
        }
        const bool asBmp = _stricmp(queryParam("fmt").c_str(), "bmp") == 0;
        std::vector<uint8_t> img;
        int ow = 0, oh = 0;
        std::string err;
        if (!debugServerUiWindowShot(name, asBmp, &img, &ow, &oh, err)) {
            sendJson(client, 503, {{"error", err}});
            return;
        }
        char hdr[160];
        int hn = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 200 OK\r\n"
                          "Content-Type: image/%s\r\n"
                          "X-Capture-W: %d\r\n"
                          "X-Capture-H: %d\r\n"
                          "Access-Control-Allow-Origin: *\r\n"
                          "Content-Length: %zu\r\n"
                          "Connection: close\r\n\r\n",
                          asBmp ? "bmp" : "png", ow, oh, img.size());
        if (hn > 0) {
            sendAll(client, hdr, (size_t)hn);
            sendAll(client, (const char*)img.data(), img.size());
        }
        return;
    }
    if (isGet && path == "/env") {
        sendJson(client, 200,
                 Env::instance().dumpJson(queryParam("prefix")));
        return;
    }
    // 单模型渲染 → PNG图片直出 — 与 rpc model.render 同一
    // 渲染核心(fbx单模型/全场景 或 粒子系统模型), 指定视角/光照。
    // GET /model_render?src=fbx&path=...&mesh=0&yaw=..&pitch=..&fov=..&w=..&h=..
    //     /model_render?src=particle&type=6&variant=2&light_roll=30
    // POST body=JSON(同rpc render args, 字段更全: target/clear/light等)。
    // 响应 image/png (clear alpha<255 → RGBA PNG可透明合成, 否则RGB24)。
    if ((isGet || isPost) && path == "/model_render") {
        nlohmann::json args = nlohmann::json::object();
        if (isPost && !body.empty()) {
            nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
            if (!j.is_discarded() && j.is_object()) args = std::move(j);
        } else {
            // GET query参数并集(数值型/字符串型均收; 未出现的键不覆盖)
            static const char* kKeys[] = {
                "src", "source", "path", "tex_dirs", "mesh", "anim", "t",
                "type", "variant", "yaw", "pitch", "dist", "fov", "target",
                "light", "light_roll", "light_pitch", "light_str",
                "env_ambient", "env_ambient_coef", "aniso_color",
                "clear", "clear_argb",
                // #2482 单粒子渲染(src=particle)专属参数
                "pose", "viewAngle", "view_angle", "settle",
                "sizeMul", "size_mul", "zoom",
                "w", "h", "metallic", "spec_scale", "aniso_strength",
                "normal_map", "alpha_cutoff", "uv_wrap_u", "uv_wrap_v"};
            for (const char* k : kKeys) {
                std::string v = queryParam(k);
                if (v.empty()) continue;
                char* endp = nullptr;
                double d = strtod(v.c_str(), &endp);
                if (endp && *endp == '\0' && v.find_first_not_of(
                        "0123456789.+-eE") == std::string::npos)
                    args[k] = d;
                else
                    args[k] = v;
            }
        }
        // 渲染/编码全程异常装甲(客户端参数形态不可控; fccRpcDispatch有
        // try/catch而HTTP端点没有, 未捕获异常会terminate整个进程)
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        bool hasAlpha = false;
        std::string err;
        int status = 400;
        bool ok = false;
        std::vector<uint8_t> png;
        try {
            ok = fccrpc::modelRenderRgba(args, rgba, w, h, hasAlpha, err);
            if (ok && !fccrpc::modelEncodePng(rgba.data(), w, h, hasAlpha, png))
                { ok = false; err = "png encode failed"; status = 500; }
        } catch (const std::exception& e) {
            ok = false;
            err = std::string("model_render: ") + e.what();
        } catch (...) {
            ok = false;
            err = "model_render: unknown exception";
        }
        if (!ok) {
            sendJson(client, status, {{"error", err}});
            return;
        }
        char hdr[192];
        int hn = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 200 OK\r\n"
                          "Content-Type: image/png\r\n"
                          "X-Model-Render-W: %d\r\n"
                          "X-Model-Render-H: %d\r\n"
                          "Access-Control-Allow-Origin: *\r\n"
                          "Content-Length: %zu\r\n"
                          "Connection: close\r\n\r\n",
                          w, h, png.size());
        if (hn > 0) {
            sendAll(client, hdr, (size_t)hn);
            sendAll(client, (const char*)png.data(), png.size());
        }
        return;
    }
    // /restart — 重启本进程。默认按原命令行参数重启;
    // ?args=<新参数串>(或 POST body JSON {"args":...} / 纯文本) 覆盖。
    // 实现: 写延迟启动bat(2s后start, 等旧进程释放端口/文件锁) →
    // CreateProcess cmd → 响应客户端 → g_viewer.shouldExit 走正常清理退出。
    if ((isGet || isPost) && path == "/restart") {
        std::string newArgs = queryParam("args");
        if (isPost && !body.empty()) {
            nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
            if (!j.is_discarded() && j.is_object() &&
                j.contains("args") && j["args"].is_string())
                newArgs = j["args"].get<std::string>();
            else if (j.is_discarded() || j.is_string())
                newArgs = body;   // 纯文本body=参数串
        }
        std::string launchCmd, workDir;
        std::string err;
        if (!debugServerRestartProcess(newArgs, launchCmd, workDir, err)) {
            sendJson(client, 500, {{"error", err}});
            return;
        }
        sendJson(client, 200, {{"ok", true},
                               {"restarting", true},
                               {"delay_s", 2},
                               {"workdir", workDir},
                               {"launch", launchCmd}});
        return;
    }
    if (path.rfind("/env/", 0) == 0) {
        std::string name = path.substr(5);
        if (isGet) {
            Env::JsonRef v;
            if (!Env::instance().getJson(name, v)) {
                sendJson(client, 404,
                         {{"error", "field not found: " + name}});
                return;
            }
            nlohmann::json out;
            out["name"] = name;
            out["value"] = std::move(v);
            sendJson(client, 200, out);
            return;
        }
        if (isPost) {
            nlohmann::json v = nlohmann::json::parse(body, nullptr, false);
            if (v.is_discarded()) {
                sendJson(client, 400, {{"error", "invalid JSON body"}});
                return;
            }
            if (!Env::instance().setJson(name, v)) {
                sendJson(client, 400,
                         {{"error", "set failed (not found / read-only / type)"}});
                return;
            }
            sendJson(client, 200, {{"ok", true}});
            return;
        }
    }
    if (isPost && path == "/lua") {
        int timeout = atoi(queryParam("timeout").c_str());
        if (timeout <= 0 || timeout > 120000) timeout = 15000;
        sendJson(client, 200, handleLuaExec(body, timeout));
        return;
    }
    // 报错信息直发端点 — 转发 ui.reload_error/reload_info。
    // body=原始错误文本(多行原样) 或 JSON{text,title,label,toast}; title/label/
    // toast 亦可走query参数。reportError线程安全(HTTP线程直接调用)。
    if (isPost && (path == "/reload_error" || path == "/reload_info")) {
        const bool isErr = (path == "/reload_error");
        std::string text = body;
        std::string title = queryParam("title");
        std::string label = queryParam("label");
        std::string toastStr = queryParam("toast");
        bool toastFlag = (toastStr == "1" || toastStr == "true");
        nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
        if (!j.is_discarded() && j.is_object()) {
            if (j.contains("text") && j["text"].is_string())
                text = j["text"].get<std::string>();
            if (j.contains("title") && j["title"].is_string())
                title = j["title"].get<std::string>();
            if (j.contains("label") && j["label"].is_string())
                label = j["label"].get<std::string>();
            if (j.contains("toast")) {
                if (j["toast"].is_boolean()) toastFlag = j["toast"].get<bool>();
                else if (j["toast"].is_string()) {
                    toastStr = j["toast"].get<std::string>();
                    toastFlag = true;
                }
            }
        }
        nlohmann::json args = {{"text", text}};
        if (!title.empty()) args["title"] = title;
        if (!label.empty()) args["label"] = label;
        if (isErr) {
            if (!toastStr.empty()) args["toast"] = toastStr;   // 失败toast文本
        } else if (toastFlag) {
            args["toast"] = true;                              // 成功toast开关
        }
        const char* result = fccRpcDispatch(
            "ui", isErr ? "reload_error" : "reload_info", args.dump().c_str());
        nlohmann::json out = nlohmann::json::parse(result ? result : "{}",
                                                   nullptr, false);
        if (out.is_discarded()) out = {{"error", "invalid rpc result"}};
        sendJson(client, 200, out);
        return;
    }
    if ((isGet || isPost) && path.rfind("/rpc/", 0) == 0) {
        // GET也放行(只读查询类op如 overlay.list/ui.actions 用GET更方便;
        // 写操作仍建议POST)
        std::string rest = path.substr(5);
        size_t slash = rest.find('/');
        if (slash == std::string::npos || slash == 0 ||
            slash + 1 >= rest.size()) {
            sendJson(client, 400,
                     {{"error", "expected /rpc/<domain>/<op>"}});
            return;
        }
        std::string domain = rest.substr(0, slash);
        std::string op = rest.substr(slash + 1);
        const char* result = fccRpcDispatch(domain.c_str(), op.c_str(),
                                            body.c_str());
        nlohmann::json out = nlohmann::json::parse(result ? result : "{}",
                                                   nullptr, false);
        if (out.is_discarded()) out = {{"error", "invalid rpc result"}};
        sendJson(client, 200, out);
        return;
    }

    sendJson(client, 404, {{"error", "unknown endpoint: " + path}});
}

// 客户端处理总入口 — 全端点异常装甲: 任何未捕获异常不允许逃出线程入口
// (std::thread 语义 = terminate → abort 整个进程; #2100: 空getter的
// bad_function_call 曾经此路径灭进程)。catch 里不用 nlohmann/sendJson
// (异常路径再抛 = 二次 terminate), 直接原始字节响应。
void handleClient(SOCKET client) {
    try {
        handleClientImpl(client);
    } catch (const std::exception& e) {
        char body[300];
        int bn = snprintf(body, sizeof(body),
                          "{\"error\":\"internal: %.220s\"}", e.what());
        if (bn < 0) bn = 0;
        char hdr[192];
        int hn = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 500 Internal Server Error\r\n"
                          "Content-Type: application/json\r\n"
                          "Content-Length: %d\r\n"
                          "Connection: close\r\n\r\n", bn);
        if (hn > 0) {
            sendAll(client, hdr, (size_t)hn);
            sendAll(client, body, (size_t)bn);
        }
        dbgPrint("[debug-server] handleClient 异常(已拦截): %s\n", e.what());
    } catch (...) {
        const char* r = "HTTP/1.1 500 Internal Server Error\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: 27\r\nConnection: close\r\n\r\n"
                        "{\"error\":\"internal: unknown\"}";
        sendAll(client, r, strlen(r));
        dbgPrint("[debug-server] handleClient 未知异常(已拦截)\n");
    }
}

void acceptLoop(int port) {
    sockaddr_in addr;
    addr.sin_family = AF_INET;
    // 默认仅回环(127.0.0.1); --host 显式指定时才绑定全部接口(跨机访问)。
    addr.sin_addr.s_addr = s_bindAll ? htonl(INADDR_ANY) : htonl(INADDR_LOOPBACK);
    // 端口fallback — bind失败(被其它进程出站连接/占用)自动+1重试
    // 共10个候选端口, 服务必须起来(调试会话不可因端口冲突而失去控制通道)。
    bool bound = false;
    for (int p = port; p < port + 10; ++p) {
        addr.sin_port = htons((u_short)p);
        if (bind(s_listenSock, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
            dbgPrint("[debug-server] bind %d 失败 (WSAGetLastError=%d), 尝试下一端口\n",
                     p, WSAGetLastError());
            continue;
        }
        port = p;
        bound = true;
        break;
    }
    if (!bound) {
        dbgPrint("[debug-server] bind %d~%d 全部失败, 服务放弃\n", port, port + 9);
        closesocket(s_listenSock);
        s_listenSock = INVALID_SOCKET;
        s_running.store(false);
        return;
    }
    if (listen(s_listenSock, 8) == SOCKET_ERROR) {
        dbgPrint("[debug-server] listen 失败 (%d)\n", WSAGetLastError());
        closesocket(s_listenSock);
        s_listenSock = INVALID_SOCKET;
        s_running.store(false);
        return;
    }
    s_port.store(port);
    s_running.store(true);
    dbgPrint("[debug-server] HTTP 调试服务已启动: http://127.0.0.1:%d "
             "(endpoints: /health /env /lua /rpc /actions /action /screenshot /input)\n",
             port);

    // #3115: 连接处理改固定 kMaxConcurrent worker 池（旧版每连接 detach = 无主线程，
    // 退出期在已释放的 DX11 device/静态上访问 = 悬垂）。池析构自动 stop→排空→join。
    s_clientPool = new fcc::threads::WorkerPool("debug/client", kMaxConcurrent);

    while (s_running.load()) {
        sockaddr_in cli;
        int cliLen = sizeof(cli);
        SOCKET client = accept(s_listenSock, (sockaddr*)&cli, &cliLen);
        if (client == INVALID_SOCKET) {
            if (!s_running.load()) break;
            continue;
        }
        if (s_active.load() >= kMaxConcurrent) {
            closesocket(client);
            continue;
        }
        s_active++;
        s_clientPool->post([client] {
            {   // 登记在飞 socket：debugServerStop 用 shutdown(SD_BOTH) 解阻塞 recv
                std::lock_guard<std::mutex> lk(s_liveSockMtx);
                s_liveSocks.push_back(client);
            }
            handleClient(client);
            std::lock_guard<std::mutex> lk(s_liveSockMtx);
            for (auto it = s_liveSocks.begin(); it != s_liveSocks.end(); ++it)
                if (*it == client) { s_liveSocks.erase(it); break; }
        });
    }
    delete s_clientPool;   // #3115: 池析构回收全部 worker（有界 join）
    s_clientPool = nullptr;
}

} // namespace

// ============================================================================
// /screenshot — 渲染帧区域抓取(默认PNG; ?fmt=bmp兼容)
// 只截取 fcc 自渲染内容(图片/粒子/面板/设置窗口全合成于DX11交换链后备缓冲),
// 读自己的渲染产物而非屏幕DC → 不触碰机主桌面其他窗口。
// 线程分工: 渲染(GX owner)线程只做 staging Map + BGRA→RGBA 像素转储(毫秒级);
// PNG/BMP 压缩编码在 HTTP 连接线程执行, 不占渲染帧预算。
// 交换链格式为 DXGI_FORMAT_B8G8R8A8_UNORM(内存字节序 B,G,R,A),
// 取通道须按实际布局重排为 RGBA。
// ============================================================================
#include "dx11_context.h"
#include <d3d11.h>
#include "adaptive_quality.h"  // (#2329) effectsDisabled: 直渲快速路径判定(screenshot数据源)
// 项目不链 uuid.lib — 本地 GUID(同 dx11_context.cpp)
static const IID IID_ID3D11Texture2D_ = {
    0x6f15aaf2, 0xd208, 0x4e89, { 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c }};

namespace {
struct SnapReq {
    std::mutex mtx;
    std::condition_variable cv;
    bool pending = false;   // HTTP线程置位 → 渲染线程消费
    bool done = false;
    int x = 0, y = 0, w = 0, h = 0;
    // (#2219) true=抓 swapchain backbuffer 全帧(含 ImGui 层) — tick 在
    // Present 前执行, Copy 提交排在 flip 之前不被 DWM 阻挡(#2100 教训);
    // 坐标系=窗口客户区像素(与 sceneTex 渲染分辨率口径可能不同)。
    // false=sceneTex 源(现状, 不含 ImGui)。
    bool fullFrame = false;
    std::vector<uint8_t> rgba;   // 紧凑RGBA(顶行优先, w*h*4); 编码前原始像素
    int ow = 0, oh = 0;
    bool ok = false;
};
SnapReq g_snap;

// (#2219) ImGui 窗口列举/截图请求 — tick(渲染线程=ImGui 上下文线程)消费。
// 列举: 遍历 GImGui->Windows 快照; 截图: 匹配窗口矩形 → 全帧裁剪。
struct UiWinReq {
    std::mutex mtx;
    std::condition_variable cv;
    bool pending = false;
    bool done = false;
    bool ok = false;
    bool wantShot = false;      // false=列举 true=截指定窗口
    std::string name;           // window_shot: 窗口名(显示名或含###全名)
    nlohmann::json windows = nlohmann::json::array();
    std::vector<uint8_t> rgba;  // window_shot: 裁剪后 RGBA
    int ow = 0, oh = 0;
    std::string err;
};
UiWinReq g_uiWin;

// ── RGBA → PNG(RGB 24bpp) 内存编码 ─────────────────────────────────────────
// stb_image_write 写到内存缓冲; alpha 不参与(后备缓冲alpha无语义, 文件更小)。
bool encodePngFromRgba(const std::vector<uint8_t>& rgba, int w, int h,
                       std::vector<uint8_t>* out) {
    out->clear();
    auto cb = [](void* ctx, void* data, int size) {
        auto* v = static_cast<std::vector<uint8_t>*>(ctx);
        const uint8_t* p = static_cast<const uint8_t*>(data);
        v->insert(v->end(), p, p + size);
    };
    std::vector<uint8_t> rgb((size_t)w * h * 3);
    for (size_t i = 0, n = (size_t)w * h; i < n; i++) {
        rgb[i*3+0] = rgba[i*4+0];   // R
        rgb[i*3+1] = rgba[i*4+1];   // G
        rgb[i*3+2] = rgba[i*4+2];   // B
    }
    if (!stbi_write_png_to_func(cb, out, w, h, 3, rgb.data(), w * 3))
        return false;
    return !out->empty();
}

// ── RGBA → BMP 24bpp 内存编码(底行优先+行4字节对齐; 兼容旧用法) ──
bool encodeBmpFromRgba(const std::vector<uint8_t>& rgba, int w, int h,
                       std::vector<uint8_t>* out) {
    const int rowB = (w * 3 + 3) & ~3;
    const size_t imgSz = (size_t)rowB * h;
    const size_t offBits = 54;
    out->assign(offBits + imgSz, 0);
    auto put16 = [&](size_t p, uint16_t v) {
        (*out)[p] = (uint8_t)(v & 0xff); (*out)[p+1] = (uint8_t)(v >> 8);
    };
    auto put32 = [&](size_t p, uint32_t v) {
        (*out)[p] = (uint8_t)(v & 0xff); (*out)[p+1] = (uint8_t)((v >> 8) & 0xff);
        (*out)[p+2] = (uint8_t)((v >> 16) & 0xff); (*out)[p+3] = (uint8_t)(v >> 24);
    };
    (*out)[0] = 'B'; (*out)[1] = 'M';
    put32(2, (uint32_t)(offBits + imgSz));
    put32(10, (uint32_t)offBits);
    put32(14, 40);                       // BITMAPINFOHEADER
    put32(18, (uint32_t)w); put32(22, (uint32_t)h);
    put16(26, 1); put16(28, 24);
    put32(34, (uint32_t)imgSz);
    put32(38, 2835); put32(42, 2835);    // 72dpi
    for (int r = 0; r < h; r++) {
        const uint8_t* src = &rgba[(size_t)r * w * 4];
        uint8_t* dst = out->data() + offBits + (size_t)(h - 1 - r) * rowB;
        for (int c = 0; c < w; c++) {
            dst[c*3+0] = src[c*4+2];   // B
            dst[c*3+1] = src[c*4+1];   // G
            dst[c*3+2] = src[c*4+0];   // R
        }
    }
    return true;
}

// ── 公共链: RGBA缓冲 → box降采样(≤maxDim) → PNG → base64(RFC 4648) ──
// 截图与硬盘图片文件两条路径共用(降采样省LLM token; 小图不放大)。
// rgba由调用方持有(stbi内存), 本函数不改写; errMsg填失败原因。

static bool rgbaToPngBase64(const stbi_uc* rgba, int iw, int ih, int maxDim,
                            std::string& pngB64, int* outW, int* outH,
                            std::string& errMsg) {
    std::vector<uint8_t> outRgba;
    int fw = iw, fh = ih;
    if (maxDim > 0 && (iw > maxDim || ih > maxDim)) {
        float sc = std::min((float)maxDim / iw, (float)maxDim / ih);
        fw = std::max(1, (int)(iw * sc));
        fh = std::max(1, (int)(ih * sc));
        outRgba.resize((size_t)fw * fh * 4);
        // box filter降采样(区块平均; RGBA)
        for (int dy = 0; dy < fh; dy++) {
            int sy0 = (int)((int64_t)dy * ih / fh);
            int sy1 = (int)((int64_t)(dy + 1) * ih / fh);
            if (sy1 <= sy0) sy1 = sy0 + 1;
            for (int dx = 0; dx < fw; dx++) {
                int sx0 = (int)((int64_t)dx * iw / fw);
                int sx1 = (int)((int64_t)(dx + 1) * iw / fw);
                if (sx1 <= sx0) sx1 = sx0 + 1;
                uint64_t r = 0, g = 0, b = 0, a = 0, n = 0;
                for (int sy = sy0; sy < sy1 && sy < ih; sy++)
                    for (int sx = sx0; sx < sx1 && sx < iw; sx++) {
                        const stbi_uc* p = rgba + ((size_t)sy * iw + sx) * 4;
                        r += p[0]; g += p[1]; b += p[2]; a += p[3]; n++;
                    }
                uint8_t* d = outRgba.data() + ((size_t)dy * fw + dx) * 4;
                if (n) {
                    d[0] = (uint8_t)(r / n);
                    d[1] = (uint8_t)(g / n);
                    d[2] = (uint8_t)(b / n);
                    d[3] = (uint8_t)(a / n);
                }
            }
        }
    } else {
        outRgba.assign(rgba, rgba + (size_t)iw * ih * 4);
    }
    std::vector<uint8_t> png;
    if (!encodePngFromRgba(outRgba, fw, fh, &png)) {
        errMsg = "png encode failed";
        return false;
    }
    if (outW) *outW = fw;
    if (outH) *outH = fh;
    // base64(RFC 4648)
    static const char* TBL =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    pngB64.clear();
    pngB64.reserve(((png.size() + 2) / 3) * 4);
    size_t i = 0;
    for (; i + 2 < png.size(); i += 3) {
        uint32_t v = (uint32_t(png[i]) << 16) | (uint32_t(png[i+1]) << 8) |
                     png[i+2];
        pngB64 += TBL[(v >> 18) & 63]; pngB64 += TBL[(v >> 12) & 63];
        pngB64 += TBL[(v >> 6) & 63];  pngB64 += TBL[v & 63];
    }
    if (i + 1 == png.size()) {
        uint32_t v = uint32_t(png[i]) << 16;
        pngB64 += TBL[(v >> 18) & 63]; pngB64 += TBL[(v >> 12) & 63];
        pngB64 += "==";
    } else if (i + 2 == png.size()) {
        uint32_t v = (uint32_t(png[i]) << 16) | (uint32_t(png[i+1]) << 8);
        pngB64 += TBL[(v >> 18) & 63]; pngB64 += TBL[(v >> 12) & 63];
        pngB64 += TBL[(v >> 6) & 63];  pngB64 += "=";
    }
    return true;
}
} // namespace

// ── 公开导出: help JSON(app.help RPC 与 HTTP /help 共用; 匿名ns内实现) ──
nlohmann::json debugServerHelpJson() { return buildHelpJson(); }

// ── 公开导出: RGBA → PNG内存编码(转发匿名ns encodePngFromRgba) ──
bool debugServerEncodePngRgba(const std::vector<uint8_t>& rgba, int w, int h,
                              std::vector<uint8_t>* out) {
    return encodePngFromRgba(rgba, w, h, out);
}

// ── 公开导出: 截图PNG base64(降采样≤maxDim) — LLM多模态视觉用 ──
// 抓取默认图片显示区(viewer.imgRect) → box降采样 → PNG → base64。
// 纯内存处理不落盘; 返回false时errMsg填原因。
bool debugServerCapturePngBase64(int maxDim, std::string& pngB64, int* outW,
                                 int* outH, std::string& errMsg,
                                 bool includeUI) {
    int x = 0, y = 0, w = 0, h = 0;
    {
        Env::JsonRef r;
        if (Env::instance().getJson("viewer.imgRect", r) && r.is_array() &&
            r.size() >= 4 && r[0].is_number() && r[2].get<double>() > 1) {
            x = (int)r[0].get<double>();
            y = (int)r[1].get<double>();
            w = (int)r[2].get<double>();
            h = (int)r[3].get<double>();
        }
    }
    std::vector<uint8_t> img;
    int ow = 0, oh = 0;
    if (!debugServerCaptureFrame(x, y, w, h, false, &img, &ow, &oh,
                                 includeUI)) {   // true=backbuffer含ImGui层
        errMsg = "capture failed (render not ready)";
        return false;
    }
    // img=PNG字节 → 解码RGBA → 公共链(降采样/编码/base64)
    int iw = 0, ih = 0, ic = 0;
    stbi_uc* rgba = stbi_load_from_memory(img.data(), (int)img.size(), &iw, &ih,
                                          &ic, 4);
    if (!rgba || iw <= 0 || ih <= 0) {
        if (rgba) stbi_image_free(rgba);
        errMsg = "png decode failed";
        return false;
    }
    bool ok = rgbaToPngBase64(rgba, iw, ih, maxDim, pngB64, outW, outH,
                              errMsg);
    stbi_image_free(rgba);
    return ok;
}

// ── 公开导出: 硬盘图片文件 → PNG base64(box降采样≤maxDim) — LLM读图用 ──
bool debugServerImageFileToPngBase64(const std::wstring& path, int maxDim,
                                     std::string& pngB64, int* outW, int* outH,
                                     std::string& errMsg) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        errMsg = "cannot open file";
        return false;
    }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)),
                               std::istreambuf_iterator<char>());
    if (bytes.empty()) {
        errMsg = "empty file";
        return false;
    }
    int iw = 0, ih = 0, ic = 0;
    stbi_uc* rgba = stbi_load_from_memory(bytes.data(), (int)bytes.size(), &iw,
                                          &ih, &ic, 4);
    if (!rgba || iw <= 0 || ih <= 0) {
        if (rgba) stbi_image_free(rgba);
        errMsg = "image decode failed (unsupported/corrupt format)";
        return false;
    }
    bool ok = rgbaToPngBase64(rgba, iw, ih, maxDim, pngB64, outW, outH,
                              errMsg);
    stbi_image_free(rgba);
    return ok;
}

// ── debug-server API 的进程内等价实现(HTTP端点与 lua fcc.* 共用) ──
// 重启进程: 默认按原命令行重放; newArgs 非空 = 绝对exe路径 + 新参数串。
// cmd /c 宽命令行直接承载 2s 延迟(ping)+start(命令行解析全程 Unicode,
// 中文安装路径/中文媒体路径零乱码 — 旧版 A 版 API + bat 落盘中转在中文
// 路径下 bat 按 ANSI 代码页解析必乱码, 2026-10-05 根治) → CreateProcessW
// → g_viewer.shouldExit 走正常清理退出。返回 false 时 errMsg 填原因。
// outLaunch/outWorkDir 出参为 UTF-8(调用方日志/JSON 响应语义)。
bool debugServerRestartProcess(const std::string& newArgs,
                               std::string& outLaunch, std::string& outWorkDir,
                               std::string& errMsg) {
  wchar_t workDirW[MAX_PATH * 2] = {0};
  GetCurrentDirectoryW(MAX_PATH * 2, workDirW);
  std::wstring launchW;
  if (newArgs.empty()) {
    launchW = GetCommandLineW();
  } else {
    wchar_t exePathW[MAX_PATH * 2] = {0};
    GetModuleFileNameW(nullptr, exePathW, MAX_PATH * 2);
    launchW = std::wstring(L"\"") + exePathW + L"\" " +
              fcc::utf8ToWide(newArgs);
  }
  outLaunch = fcc::wideToUtf8(launchW);
  outWorkDir = fcc::wideToUtf8(workDirW);
  // ping -n 3 ≈2s 等旧进程释放端口/文件锁; start 让新实例脱离 cmd 生存期
  std::wstring inner = L"ping -n 3 127.0.0.1 >nul & cd /d \"" +
                       std::wstring(workDirW) + L"\" & start \"\" " + launchW;
  std::wstring cmdLine = L"cmd.exe /c " + inner;
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  BOOL created = CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr,
                                FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                                &si, &pi);
  if (!created) {
    errMsg = "CreateProcess failed (gle=" + std::to_string(GetLastError()) + ")";
    return false;
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  dbgPrint("[debug-server] restart requested: %s\n", outLaunch.c_str());
  g_viewer.shouldExit = true;   // 主循环走正常清理路径退出
  return true;
}

// 截图保存到文件(与 GET /screenshot 同源): fmt "png"(默认)|"bmp";
// explicitRect=false 时默认取 viewer.imgRect(图片显示区域)。返回 false 时
// errMsg 填原因, 成功 outW/outH 填实际尺寸。
bool debugServerScreenshotToFile(const std::string& pathUtf8,
                                 const std::string& fmt,
                                 bool explicitRect, int x, int y, int w, int h,
                                 int* outW, int* outH, std::string& errMsg) {
  if (!explicitRect) {
    Env::JsonRef r;
    if (Env::instance().getJson("viewer.imgRect", r) && r.is_array() &&
        r.size() >= 4 && r[0].is_number() && r[2].get<double>() > 1) {
      x = (int)r[0].get<double>();
      y = (int)r[1].get<double>();
      w = (int)r[2].get<double>();
      h = (int)r[3].get<double>();
    }
  }
  const bool asBmp = _stricmp(fmt.c_str(), "bmp") == 0;
  std::vector<uint8_t> img;
  int ow = 0, oh = 0;
  if (!debugServerCaptureFrame(x, y, w, h, asBmp, &img, &ow, &oh)) {
    errMsg = "capture failed (render not ready / timeout / concurrent capture)";
    return false;
  }
  FILE* f = fcc::fileOpen(pathUtf8.c_str(), "wb");
  if (!f) { errMsg = "cannot open file: " + pathUtf8; return false; }
  fwrite(img.data(), 1, img.size(), f);
  fclose(f);
  if (outW) *outW = ow;
  if (outH) *outH = oh;
  return true;
}


// ── 全屏粒子(FS)层截图 — HTTP /fs_screenshot 与 RPC fs域共用 ──
// 数据源=main_dx11渲染worker的FS回读缓冲(seqlock快照, 预乘RGBA);
// PNG/BMP编码在本(HTTP连接)线程。pathUtf8非空=写文件; 否则pngB64返回base64。
bool debugServerFsScreenshot(const std::string& pathUtf8,
                             const std::string& fmt,
                             int reqX, int reqY, int reqW, int reqH,
                             int* outW, int* outH,
                             std::string& pngB64, std::string& errMsg) {
    const bool asBmp = _stricmp(fmt.c_str(), "bmp") == 0;
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    if (!debugServerFsFrameSnapshot(rgba, w, h, reqX, reqY, reqW, reqH)) {
        errMsg = "fs capture failed (no fullscreen-particle frame yet)";
        return false;
    }
    std::vector<uint8_t> img;
    if (asBmp) {
        if (!encodeBmpFromRgba(rgba, w, h, &img)) {
            errMsg = "bmp encode failed";
            return false;
        }
    } else {
        if (!encodePngFromRgba(rgba, w, h, &img)) {
            errMsg = "png encode failed";
            return false;
        }
    }
    if (outW) *outW = w;
    if (outH) *outH = h;
    if (!pathUtf8.empty()) {
        FILE* f = fcc::fileOpen(pathUtf8.c_str(), "wb");
        if (!f) { errMsg = "cannot open file: " + pathUtf8; return false; }
        fwrite(img.data(), 1, img.size(), f);
        fclose(f);
        return true;
    }
    // base64(RFC 4648, 带填充) — lua侧用任意b64解码即可还原PNG字节
    static const char* TBL =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    pngB64.reserve(((img.size() + 2) / 3) * 4);
    size_t i = 0;
    for (; i + 2 < img.size(); i += 3) {
        uint32_t n = (uint32_t(img[i]) << 16) | (uint32_t(img[i+1]) << 8) |
                     img[i+2];
        pngB64 += TBL[(n >> 18) & 63]; pngB64 += TBL[(n >> 12) & 63];
        pngB64 += TBL[(n >> 6) & 63];  pngB64 += TBL[n & 63];
    }
    if (i + 1 == img.size()) {
        uint32_t n = uint32_t(img[i]) << 16;
        pngB64 += TBL[(n >> 18) & 63]; pngB64 += TBL[(n >> 12) & 63];
        pngB64 += "==";
    } else if (i + 2 == img.size()) {
        uint32_t n = (uint32_t(img[i]) << 16) | (uint32_t(img[i+1]) << 8);
        pngB64 += TBL[(n >> 18) & 63]; pngB64 += TBL[(n >> 12) & 63];
        pngB64 += TBL[(n >> 6) & 63];  pngB64 += "=";
    }
    return true;
}

// (#2219) fullFrame=true: 抓 backbuffer 全帧(含 ImGui 层, 坐标=客户区像素);
// false: sceneTex 源(现状, 渲染分辨率坐标, 不含 ImGui)。
bool debugServerCaptureFrame(int x, int y, int w, int h, bool asBmp,
                             std::vector<uint8_t>* outImg, int* outW, int* outH,
                             bool fullFrame) {
    {
        std::lock_guard<std::mutex> lk(g_snap.mtx);
        if (g_snap.pending) return false;   // 上一请求未消费(并发占用)
        g_snap.x = x; g_snap.y = y; g_snap.w = w; g_snap.h = h;
        g_snap.fullFrame = fullFrame;
        g_snap.pending = true; g_snap.done = false; g_snap.ok = false;
        wake::notify();   // 序14/16: 采集请求须醒着消费 → 即时唤醒休眠门
        dbgPrint("[snapDiag] req x=%d y=%d w=%d h=%d full=%d\n", x, y, w, h,
                 (int)fullFrame);
    }
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(2500);
    std::unique_lock<std::mutex> lk(g_snap.mtx);
    g_snap.cv.wait_until(lk, deadline, [] { return g_snap.done; });
    if (!g_snap.done || !g_snap.ok) {
        g_snap.pending = false;             // 超时作废(防僵尸请求)
        return false;
    }
    std::vector<uint8_t> rgba;
    rgba.swap(g_snap.rgba);
    *outW = g_snap.ow; *outH = g_snap.oh;
    g_snap.pending = false;
    lk.unlock();
    // PNG/BMP 编码在本(HTTP连接)线程: 渲染线程只做像素转储, 压缩耗时
    // (1080p PNG 约 20-60ms)不占渲染帧预算。
    return asBmp ? encodeBmpFromRgba(rgba, *outW, *outH, outImg)
                 : encodePngFromRgba(rgba, *outW, *outH, outImg);
}

bool debugServerCapturePending() {
    std::lock_guard<std::mutex> lk(g_snap.mtx);
    return g_snap.pending && !g_snap.done;
}

// 序16: debug-server 域唤醒源注册（采集请求须醒着消费）— 状态归本模块。
void debugServerRegisterWakeSources() {
    wake::add("debug.capture", wake::kCatDebugCapture,
              wake::kSleepGate | wake::kEdIdleGate,
              [](const wake::FrameCtx&) { return debugServerCapturePending(); });
}

// 序16: 唤醒源注册表快照（/wake）— 用主循环最近一次判据逐源求值。
bool debugServerWakeSnapshot(nlohmann::json* out) {
    if (!out) return false;
    const wake::FrameCtx ctx = wake::lastCtx();
    nlohmann::json arr = nlohmann::json::array();
    long long sleepHits = 0;
    for (const auto& s : wake::sources()) {
        nlohmann::json e;
        e["name"] = s.name;
        e["category"] = (long long)s.category;
        e["consumers"] = (long long)s.consumers;
        e["hits"] = (long long)s.hits;
        bool live = false;
        try { live = s.pred(ctx); } catch (...) { LOGW("[wake] 源求值异常\n"); }
        e["live"] = live;
        if ((s.consumers & wake::kSleepGate) && live) sleepHits++;
        arr.push_back(e);
    }
    nlohmann::json j;
    j["sources"] = arr;
    j["count"] = (long long)wake::sources().size();
    j["missingCategories"] =
        (long long)(wake::kRequiredMask & ~wake::registeredCategories());
    j["sleepGateWake"] = sleepHits > 0;   // true=当前判据禁止休眠（醒着）
    j["lastCtx"] = {{"now", ctx.now}, {"sceneSigStatic", ctx.sceneSigStatic},
                    {"widCompositionActive", ctx.widCompositionActive},
                    {"widCompDue", ctx.widCompDue}, {"uiActive", ctx.uiActive}};
    *out = j;
    return true;
}

void debugServerCaptureFrameTick() {
    // #2100/#2300 非阻塞回读: 本函数运行在主(渲染)线程帧循环 — 任何阻塞式
    // GPU等待都会在GPU争用时卡死主线程(AI助手本机LLM推理共卡GPU时Copy+Map
    // 实测可达数秒, 主线程>5s无心跳→watchdog判死弹窗"自动退出")。
    // 方案: stage0建staging+提交Copy(立即返回) → 每帧Map(DO_NOT_WAIT)轮询,
    // WAS_STILL_DRAWING=下帧再试, 2.5s预算内未完成=截图失败。主线程永不阻塞。
    // (同步Map旧版假设"sceneTex自有资源Map即时完成"在GPU被外部负载饱和时不成立)
    static ID3D11Texture2D* s_staging = nullptr;
    static int s_stW = 0, s_stH = 0;
    static int s_stage = 0;          // 0=待提交Copy 1=回读轮询中
    static double s_copySubmitT = 0.0;
    static int s_subW = 0, s_subH = 0;      // stage1轮询中请求的提交参数
    static bool s_subFull = false;
    DX11Ctx& dx = g_dx11;
    auto fail = [&] {
        std::lock_guard<std::mutex> lk(g_snap.mtx);
        g_snap.done = true; g_snap.ok = false;
        g_snap.cv.notify_all();
        if (s_staging) { s_staging->Release(); s_staging = nullptr; s_stW = s_stH = 0; }
        s_stage = 0;
    };
    if (!dx.swapChain || !dx.device || !dx.context) { fail(); return; }

    int x = 0, y = 0, w = 0, h = 0;
    bool fullFrame = false;
    bool snapReq = false;
    {
        std::lock_guard<std::mutex> lk(g_snap.mtx);
        if (g_snap.pending && !g_snap.done) {
            snapReq = true;
            x = g_snap.x; y = g_snap.y; w = g_snap.w; h = g_snap.h;
            fullFrame = g_snap.fullFrame;
        } else {
            // 请求方已超时取走/作废: 残留stage=1的轮询状态归零(staging保留复用)
            s_stage = 0;
        }
    }
    // (#2219) ImGui 窗口列举请求(g_uiWin)与截图请求(g_snap)共用本tick: 两者都无
    // 请求才返回。旧版只认 g_snap → /ui_windows 恒 timeout("render stalled?")。
    {
        std::lock_guard<std::mutex> lk(g_uiWin.mtx);
        if (!snapReq && !g_uiWin.pending) return;
    }
    if (snapReq && w <= 0 && h <= 0 && !fullFrame) { fail(); return; }
    // 竞态防护: 旧请求超时作废与新请求同帧接力时(pending短暂false→true),
    // stage1残留的旧Copy轮询参数与新请求不符 → 作废重提交(防staging尺寸错配)
    if (s_stage == 1 && (w != s_subW || h != s_subH || fullFrame != s_subFull))
        s_stage = 0;
    auto steadyNow = [] {
        return std::chrono::duration<double>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    };

    if (snapReq && s_stage == 0) {
        // ── 提交阶段(每请求一次): 建staging+提交CopySubresourceRegion ──
        // 数据源: fullFrame=backbuffer(含ImGui, 本tick在Present前, Copy排在本帧
        // flip之前); 否则sceneTex(自有离屏场景RT, 无flip交互)。
        // (#2329) 直渲快速路径修正: 特效全禁时主循环直画backbuffer跳过sceneTex
        // 中转(dx11UseDirectBackbuf, 与aq::effectsDisabled()同源判定) — 此时
        // sceneTex为旧帧/初始黑, default变体同样改用backbuffer(本帧完整内容,
        // Present前时点含UI; imgRect裁剪像素域与sceneTex一致)。
        // (#2356) WARP例外: 快速渲染模式(g_fastRenderMode, BasicRenderDriver/
        // FL<11_0触发)下 dx11UseDirectBackbuf() 恒false — 渲染/composite/UI全在
        // sceneTex, dx11Present走回读+UPLW从不上屏 → backbuffer从不被写入(全零),
        // 且该模式特效恒锁定"无"(effectsDisabled()==true) → 必误选backbuffer,
        // 抓出全黑图。数据源强制回落sceneTex(含场景+UI, 与UPLW呈现内容一致)。
        s_copySubmitT = steadyNow();
        const bool useBackbuffer =
            !g_fastRenderMode &&  // #2356 WARP: backbuffer无内容, 必用sceneTex
            !dx11UplwPresentActive() &&  // #2550 Intel UPLW同理: UPLW像素流=sceneTex回读,
                                   // backbuffer闲置(swapchain blt链无人present);
                                   // (#2665) wid合成期backbuffer有DComp合成内容→用BB
            (fullFrame || aq::effectsDisabled());  // #2329 直渲路径数据源适配
        ID3D11Texture2D* srcTex = nullptr;
        if (useBackbuffer) {
            HRESULT hrb =
                dx.swapChain->GetBuffer(0, IID_ID3D11Texture2D_, (void**)&srcTex);
            if (FAILED(hrb) || !srcTex) { fail(); return; }
        } else {
            if (!dx.sceneTex) { fail(); return; }
            srcTex = dx.sceneTex;
            srcTex->AddRef();  // 统一生命周期(下方Release)
        }
        {
            D3D11_TEXTURE2D_DESC d;
            srcTex->GetDesc(&d);
            const int W = (int)d.Width, H = (int)d.Height;
            x = x < 0 ? 0 : (x >= W ? W - 1 : x);
            y = y < 0 ? 0 : (y >= H ? H - 1 : y);
            w = (w <= 0 || x + w > W) ? (W - x) : w;
            h = (h <= 0 || y + h > H) ? (H - y) : h;
            if (w <= 0 || h <= 0) { srcTex->Release(); fail(); return; }
            // (#2564) staging 按 尺寸+源格式 键控 (源在 sceneTex=16F 与
            // backbuffer=8/10bit 间切换时格式不同, 跨格式拷贝非法)
            static DXGI_FORMAT s_stFmt = DXGI_FORMAT_UNKNOWN;
            if (!s_staging || s_stW != w || s_stH != h || s_stFmt != d.Format) {
                if (s_staging) { s_staging->Release(); s_staging = nullptr; }
                D3D11_TEXTURE2D_DESC sd = d;
                sd.Width = (UINT)w; sd.Height = (UINT)h;
                sd.MipLevels = 1; sd.ArraySize = 1;
                sd.SampleDesc.Count = 1; sd.SampleDesc.Quality = 0;
                sd.Usage = D3D11_USAGE_STAGING;
                sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                sd.MiscFlags = 0;
                if (FAILED(dx.device->CreateTexture2D(&sd, nullptr, &s_staging)) ||
                    !s_staging) {
                    srcTex->Release();
                    fail(); return;
                }
                s_stW = w; s_stH = h;
                s_stFmt = sd.Format;
            }
            D3D11_BOX box{ (UINT)x, (UINT)y, 0u,
                           (UINT)(x + w), (UINT)(y + h), 1u };
            dx.context->CopySubresourceRegion(s_staging, 0, 0, 0, 0,
                                              srcTex, 0, &box);
        }   // 数据源分支
        srcTex->Release();
        dx.context->Flush();   // DO_NOT_WAIT前提: 确保Copy已提交GPU队列
                               // (运行时批处理未Flush时Map可能永远WAS_STILL_DRAWING)
        s_subW = w; s_subH = h; s_subFull = fullFrame;   // 轮询期参数快照
        s_stage = 1;
        dbgPrint("[snapDiag] copy submitted %dx%d full=%d src=%s\n", w, h,
                 (int)fullFrame, useBackbuffer ? "backbuffer" : "sceneTex");
        // 落到下方Map轮询(首帧即尝试, GPU闲时同帧完成)
    }
    if (snapReq && s_stage == 1) {
        // ── 回读轮询: DO_NOT_WAIT非阻塞Map, 未就绪下一帧再试 ──
        D3D11_MAPPED_SUBRESOURCE mp;
        HRESULT hr = dx.context->Map(s_staging, 0, D3D11_MAP_READ,
                                     D3D11_MAP_FLAG_DO_NOT_WAIT, &mp);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
            // GPU未完成Copy(共卡负载争用): 2.5s预算内下帧重试, 主线程不阻塞
            if (steadyNow() - s_copySubmitT > 2.5) {
                dbgPrint("[snapDiag] readback timeout %.0fms\n",
                         (steadyNow() - s_copySubmitT) * 1000.0);
                fail();
            }
            return;
        }
        if (FAILED(hr) || !mp.pData) {
            dbgPrint("[snapDiag] Map failed hr=0x%08lx\n", (unsigned long)hr);
            fail(); return;
        }
        dbgPrint("[snapDiag] readback ready %.1fms\n",
                 (steadyNow() - s_copySubmitT) * 1000.0);
        // (#2564) RGBA 紧凑转储(顶行优先) — 格式感知换算 (dx11_context 公共
        // 接口): B8G8R8A8 直拷 / R16G16B16A16 half→255 / R10G10B10A2 PQ逆→sRGB。
        // 换算输出 BGRA 字节序 → B/G 交换为 RGBA (A原样, PNG/BMP不使用)。
        std::vector<uint8_t> bgra((size_t)w * h * 4);
        if (!dx11MapStagingToBgra(s_staging, mp, bgra.data(), w, h)) {
            dx.context->Unmap(s_staging, 0);
            fail(); return;
        }
        dx.context->Unmap(s_staging, 0);
        for (size_t i = 0; i + 3 < bgra.size(); i += 4) {
            uint8_t t = bgra[i]; bgra[i] = bgra[i + 2]; bgra[i + 2] = t;
        }
        std::vector<uint8_t>& rgba = bgra;
        {
            std::lock_guard<std::mutex> lk(g_snap.mtx);
            g_snap.rgba.swap(rgba);
            g_snap.ow = w; g_snap.oh = h;
            g_snap.done = true; g_snap.ok = true;
        }
        g_snap.cv.notify_all();
        s_stage = 0;                   // staging 保留复用
    }

    // ── (#2219) ImGui 窗口列举/截图请求消费(渲染线程=ImGui 上下文线程) ──
    {
        std::lock_guard<std::mutex> lk(g_uiWin.mtx);
        if (!g_uiWin.pending || g_uiWin.done) return;
    }
    auto uiWinFail = [](const char* why) {
        std::lock_guard<std::mutex> lk(g_uiWin.mtx);
        g_uiWin.err = why;
        g_uiWin.done = true; g_uiWin.ok = false;
        g_uiWin.cv.notify_all();
    };
    ImGuiContext* ic = ImGui::GetCurrentContext();
    if (!ic) { uiWinFail("imgui context not ready"); return; }
    if (!g_uiWin.wantShot) {
        // 列举: name=显示名(### 前), pos/size=窗口矩形(客户区像素)
        nlohmann::json arr = nlohmann::json::array();
        for (ImGuiWindow* w : ic->Windows) {
            if (!w) continue;
            const char* full = w->Name ? w->Name : "?";
            const char* hash = strstr(full, "###");
            char disp[160];
            snprintf(disp, sizeof(disp), "%.*s",
                     (int)(hash ? hash - full : strlen(full)), full);
            arr.push_back({
                {"name", disp},
                {"full_name", full},
                {"pos", {w->Pos.x, w->Pos.y}},
                {"size", {w->Size.x, w->Size.y}},
                {"visible", w->WasActive && !w->Hidden},
                {"collapsed", w->Collapsed},
            });
        }
        std::lock_guard<std::mutex> lk(g_uiWin.mtx);
        g_uiWin.windows = std::move(arr);
        g_uiWin.done = true; g_uiWin.ok = true;
        g_uiWin.cv.notify_all();
        return;
    }
    // 截指定窗口: 匹配(显示名/全名/不分大小写子串) → 全帧抓取 → 裁剪
    ImGuiWindow* hit = nullptr;
    char wantLow[160], winLow[160];
    {
        const std::string& q = g_uiWin.name;
        for (int i = 0; q[i] && i < 158; i++)
            wantLow[i] = (char)tolower((unsigned char)q[i]);
        wantLow[q.size() < 158 ? q.size() : 158] = '\0';
        auto ieq = [](const char* a, const char* b) {
            while (*a && *b) { if (tolower((unsigned char)*a) !=
                                   tolower((unsigned char)*b)) return false; ++a; ++b; }
            return *a == '\0' && *b == '\0';
        };
        for (ImGuiWindow* w : ic->Windows) {
            if (!w || !w->Name) continue;
            const char* full = w->Name;
            const char* hash = strstr(full, "###");
            if (ieq(full, g_uiWin.name.c_str())) { hit = w; break; }
            if (hash && ieq(std::string(full, hash - full).c_str(),
                            g_uiWin.name.c_str())) { hit = w; break; }
        }
        if (!hit) {
            for (ImGuiWindow* w : ic->Windows) {   // 兜底: 子串匹配
                if (!w || !w->Name) continue;
                const char* full = w->Name;
                const char* hash2 = strstr(full, "###");
                snprintf(winLow, sizeof(winLow), "%.*s",
                         (int)(hash2 ? hash2 - full : strlen(full)), full);
                if (strstr(winLow, wantLow) == winLow) { hit = w; break; }
            }
        }
    }
    if (!hit) { uiWinFail("window not found (GET /ui_windows 列出全部)"); return; }
    if (!dx.device || !dx.context ||
        (!dx.swapChain && !g_fastRenderMode)) {
        uiWinFail("d3d not ready"); return;
    }
    // (#2356) 数据源: 正常路径=backbuffer(含ImGui层, 本tick在Present前的
    // 完整帧时点); WARP快速渲染模式(g_fastRenderMode)下UI全画在sceneTex、
    // dx11Present走回读+UPLW从不写backbuffer → 取sceneTex(与呈现内容一致)。
    // (#2550) Intel UPLW同款: UPLW下渲染/UI全在sceneTex, backbuffer闲置。
    ID3D11Texture2D* bb = nullptr;
    if (g_fastRenderMode || dx11UplwPresentActive()) {
        if (!dx.sceneTex) { uiWinFail("sceneTex not ready"); return; }
        bb = dx.sceneTex;
        bb->AddRef();   // 统一生命周期(下方Release)
    } else if (FAILED(dx.swapChain->GetBuffer(0, IID_ID3D11Texture2D_,
                                              (void**)&bb)) || !bb) {
        uiWinFail("GetBuffer failed"); return;
    }
    D3D11_TEXTURE2D_DESC d;
    bb->GetDesc(&d);
    const int W = (int)d.Width, H = (int)d.Height;
    // 窗口矩形(ImGui 坐标=客户区像素) → 夹取到源纹理
    int rx = (int)hit->Pos.x, ry = (int)hit->Pos.y;
    int rw = (int)hit->Size.x, rh = (int)hit->Size.y;
    if (rx < 0) { rw += rx; rx = 0; }
    if (ry < 0) { rh += ry; ry = 0; }
    if (rw > W - rx) rw = W - rx;
    if (rh > H - ry) rh = H - ry;
    if (rw <= 0 || rh <= 0) {
        bb->Release();
        uiWinFail("window off-screen"); return;
    }
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Width = (UINT)rw; sd.Height = (UINT)rh;
    sd.MipLevels = 1; sd.ArraySize = 1;
    sd.SampleDesc.Count = 1; sd.SampleDesc.Quality = 0;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ID3D11Texture2D* stg = nullptr;
    if (FAILED(dx.device->CreateTexture2D(&sd, nullptr, &stg)) || !stg) {
        bb->Release();
        uiWinFail("staging create failed"); return;
    }
    D3D11_BOX box{ (UINT)rx, (UINT)ry, 0u, (UINT)(rx + rw), (UINT)(ry + rh), 1u };
    dx.context->CopySubresourceRegion(stg, 0, 0, 0, 0, bb, 0, &box);
    bb->Release();
    D3D11_MAPPED_SUBRESOURCE mp;
    if (FAILED(dx.context->Map(stg, 0, D3D11_MAP_READ, 0, &mp))) {
        stg->Release();
        uiWinFail("Map failed"); return;
    }
    std::vector<uint8_t> bgra((size_t)rw * rh * 4);
    // (#2564) 格式感知换算 (16F/PQ 10bit 支持) → BGRA→RGBA
    if (!dx11MapStagingToBgra(stg, mp, bgra.data(), rw, rh)) {
        dx.context->Unmap(stg, 0);
        stg->Release();
        uiWinFail("unsupported source format"); return;
    }
    dx.context->Unmap(stg, 0);
    stg->Release();
    for (size_t i = 0; i + 3 < bgra.size(); i += 4) {
        uint8_t t = bgra[i]; bgra[i] = bgra[i + 2]; bgra[i + 2] = t;
    }
    {
        std::lock_guard<std::mutex> lk(g_uiWin.mtx);
        g_uiWin.rgba.swap(bgra);
        g_uiWin.ow = rw; g_uiWin.oh = rh;
        g_uiWin.done = true; g_uiWin.ok = true;
        g_uiWin.cv.notify_all();
    }
}

// ── (#2219) ImGui 窗口列举/截图 — HTTP 线程入口 ──────────────────────────
// 置请求 → 渲染线程下一帧 tick 消费; PNG 编码在本线程。
bool debugServerUiWindows(nlohmann::json* out, std::string& err) {
    {
        std::lock_guard<std::mutex> lk(g_uiWin.mtx);
        if (g_uiWin.pending) { err = "busy (previous request pending)"; return false; }
        g_uiWin.wantShot = false;
        g_uiWin.pending = true; g_uiWin.done = false; g_uiWin.ok = false;
        g_uiWin.err.clear();
    }
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(2500);
    std::unique_lock<std::mutex> lk(g_uiWin.mtx);
    g_uiWin.cv.wait_until(lk, deadline, [] { return g_uiWin.done; });
    if (!g_uiWin.done || !g_uiWin.ok) {
        g_uiWin.pending = false;
        err = g_uiWin.err.empty() ? "timeout (render stalled?)" : g_uiWin.err;
        return false;
    }
    *out = g_uiWin.windows;
    g_uiWin.pending = false;
    return true;
}

bool debugServerUiWindowShot(const std::string& name, bool asBmp,
                             std::vector<uint8_t>* outImg, int* outW, int* outH,
                             std::string& err) {
    {
        std::lock_guard<std::mutex> lk(g_uiWin.mtx);
        if (g_uiWin.pending) { err = "busy (previous request pending)"; return false; }
        g_uiWin.wantShot = true;
        g_uiWin.name = name;
        g_uiWin.pending = true; g_uiWin.done = false; g_uiWin.ok = false;
        g_uiWin.err.clear();
    }
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(2500);
    std::unique_lock<std::mutex> lk(g_uiWin.mtx);
    g_uiWin.cv.wait_until(lk, deadline, [] { return g_uiWin.done; });
    if (!g_uiWin.done || !g_uiWin.ok) {
        g_uiWin.pending = false;
        err = g_uiWin.err.empty() ? "timeout (render stalled?)" : g_uiWin.err;
        return false;
    }
    std::vector<uint8_t> rgba;
    rgba.swap(g_uiWin.rgba);
    int w = g_uiWin.ow, h = g_uiWin.oh;
    g_uiWin.pending = false;
    lk.unlock();
    *outW = w; *outH = h;
    return asBmp ? encodeBmpFromRgba(rgba, w, h, outImg)
                 : encodePngFromRgba(rgba, w, h, outImg);
}

// ============================================================================
// 公开接口
// ============================================================================
int debugServerStart(int port) {
    if (s_running.load()) return s_port.load();
    if (port <= 0) port = kDefaultPort;

    // debug-server=调试模式 → 统一日志文件同步开启(幂等)
    setDebugEnabled(true);

    if (!s_wsaInited.exchange(true)) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            s_wsaInited.store(false);
            dbgPrint("[debug-server] WSAStartup 失败\n");
            return -1;
        }
    }

    s_listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s_listenSock == INVALID_SOCKET) {
        dbgPrint("[debug-server] socket 创建失败\n");
        return -1;
    }
    // 允许退出后快速重启(SO_REUSEADDR)
    BOOL reuse = TRUE;
    setsockopt(s_listenSock, SOL_SOCKET, SO_REUSEADDR,
               (const char*)&reuse, sizeof(reuse));

    if (s_acceptThread.joinable()) s_acceptThread.join();
    s_port.store(-1);
    s_acceptThread = std::thread(acceptLoop, port);
    // 等待绑定结果(bind 失败会清 s_running)
    for (int i = 0; i < 100 && !s_running.load() && port > 0; i++) {
        if (s_listenSock == INVALID_SOCKET) break;  // bind 失败路径
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return s_running.load() ? s_port.load() : -1;
}

void debugServerStop() {
    if (!s_running.exchange(false)) return;
    if (s_listenSock != INVALID_SOCKET) {
        // 唤醒阻塞的 accept
        closesocket(s_listenSock);
        s_listenSock = INVALID_SOCKET;
    }
    // #3115: 先 shutdown 在飞连接（解阻塞 recv）+ 停池 → worker 自然退出；
    // acceptLoop 末尾的池析构做有界 join（旧版只 join accept 线程，detached
    // 连接线程可能在 DX11 device 释放后继续访问 = 悬垂）。
    {
        std::lock_guard<std::mutex> lk(s_liveSockMtx);
        for (SOCKET s : s_liveSocks) shutdown(s, SD_BOTH);
    }
    if (s_clientPool) s_clientPool->requestStop();
    if (s_acceptThread.joinable()) s_acceptThread.join();
    dbgPrint("[debug-server] 已停止\n");
}

bool debugServerRunning() { return s_running.load(); }

void debugServerSetBindAll(bool v) { s_bindAll = v; }

// lua 结果共享 stash(主循环 --lua pump 转发非本任务结果; 防跨消费者丢失)
void debugServerStashLuaResult(int64_t taskId, const char* output) {
    if (taskId <= 0 || !output) return;
    std::lock_guard<std::mutex> lk(s_resultMtx);
    if (s_stashedResults.size() > 64) s_stashedResults.clear();
    s_stashedResults[taskId] = output;
}

// ============================================================================
// --host 客户端: POST → 远程 debug-server (fcc --host <addr[:port]> --lua ...)
// ============================================================================
bool debugServerHttpPost(const std::string& host, int port,
                         const std::string& path, const std::string& body,
                         int timeoutMs, std::string& respBody,
                         std::string& errMsg) {
    if (host.empty() || port <= 0) {
        errMsg = "invalid host/port";
        return false;
    }
    if (!s_wsaInited.exchange(true)) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            s_wsaInited.store(false);
            errMsg = "WSAStartup failed";
            return false;
        }
    }
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { errMsg = "socket() failed"; return false; }
    // 连接超时(非阻塞 connect + select)
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        // 域名解析(支持主机名)
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) {
            errMsg = "cannot resolve host: " + host;
            closesocket(s);
            return false;
        }
        addr.sin_addr = ((sockaddr_in*)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    connect(s, (sockaddr*)&addr, sizeof(addr));
    fd_set wset;
    FD_ZERO(&wset);
    FD_SET(s, &wset);
    // 连接超时上限15s(不可达主机快速失败; 整体读超时仍为 timeoutMs)
    int connTimeout = timeoutMs < 15000 ? timeoutMs : 15000;
    timeval tv{(long)(connTimeout / 1000),
               (long)((connTimeout % 1000) * 1000)};
    if (select(0, nullptr, &wset, nullptr, &tv) <= 0) {
        errMsg = "connect timeout: " + host + ":" + std::to_string(port);
        closesocket(s);
        return false;
    }
    // 恢复阻塞 + 收发超时
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    DWORD rcvTimeout = (DWORD)timeoutMs;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcvTimeout,
               sizeof(rcvTimeout));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&rcvTimeout,
               sizeof(rcvTimeout));

    char header[1024];
    int hn = snprintf(header, sizeof(header),
                      "POST %s HTTP/1.1\r\n"
                      "Host: %s:%d\r\n"
                      "Content-Type: text/plain; charset=utf-8\r\n"
                      "Content-Length: %zu\r\n"
                      "Connection: close\r\n\r\n",
                      path.c_str(), host.c_str(), port, body.size());
    if (hn <= 0 || !sendAll(s, header, (size_t)hn) ||
        !sendAll(s, body.data(), body.size())) {
        errMsg = "send failed";
        closesocket(s);
        return false;
    }
    // 读全部响应
    std::string resp;
    char tmp[16384];
    while (true) {
        int n = recv(s, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        resp.append(tmp, (size_t)n);
    }
    closesocket(s);
    size_t hdrEnd = resp.find("\r\n\r\n");
    if (hdrEnd == std::string::npos) {
        errMsg = "invalid http response";
        return false;
    }
    // 状态码
    int status = 0;
    sscanf_s(resp.c_str(), "HTTP/1.%*d %d", &status);
    respBody = resp.substr(hdrEnd + 4);
    if (status != 200) {
        errMsg = "http status " + std::to_string(status);
        return false;
    }
    return true;
}
