// ============================================================================
// llm_agent.cpp — AI助手 Agent 实现(工具循环)
//
// 核心循环: 系统提示词+会话历史 → chatCompletion(流式) →
//   有 tool_calls → 执行工具 → role:tool 消息回填 → 循环(≤max_steps)；
//   纯文本 → 终答(Done)。
// 工具: fcc_rpc(软件全部RPC域) / screenshot(截图附下一条合成user消息) /
//       lua(脚本执行) / read·write·grep(文件; read支持图片多模态输入,
//       grep自动安装ripgrep加速) / web_search(网页搜索) / download(下载
//       到临时目录) / cmd(命令执行; 后三组可配置开关)。
//
// 线程: 常驻 worker(条件变量驱动)。网络IO/工具执行均在 worker 线程;
// mutex 只保护短临界区(历史追加/事件/流式文本)。主线程永不 join worker
// (除 shutdown 退出路径) — startChat 仅 cancel+入队+notify。
// ============================================================================
#include "llm_agent.h"
#include "llm_client.h"
#include "../worker_pool.h"   // #3115 命名线程生命周期（ripgrep安装等一次性线程入注册表）

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <mutex>
#include <regex>
#include <thread>

#include <windows.h>   // CreateProcessW(cmd工具)

#include "../config.h"
#include "../debug_server.h"
#include "../fcc_rpc.h"
#include "../log.h"
#include "../net/net_http.h"
#include "../plugins/plugin_host.h"
#include "../settings_ui.h"
#include "../viewer.h"   // currentSource(工作目录默认=图片目录)
#include "stb_image.h"   // screenshot_frames帧解码(拼网格)

using nlohmann::json;

namespace llm {
namespace {

// ── 状态机 ──────────────────────────────────────────────────────────────────
enum class St { Idle = 0, Running, Done, Error, Cancelled };
const char* stName(St s) {
    switch (s) {
    case St::Idle: return "idle";
    case St::Running: return "running";
    case St::Done: return "done";
    case St::Error: return "error";
    case St::Cancelled: return "cancelled";
    }
    return "?";
}

// ── 会话(全局单例) ──────────────────────────────────────────────────────────
struct Session {
    std::mutex mtx;                  // history/events/streaming/lastTool/lastError
    std::vector<Msg> history;        // 会话历史(不含system提示词)
    std::vector<AgentEvent> events;  // 环形(≤kMaxEvents)
    int droppedEvents = 0;           // 环形挤出的最旧条数(绝对序号=dropped+pos)
    std::string streamingText;       // 当前轮流式回答(UI实时显示)
    std::string streamingReasoning;  // 流式思考(Qwen3)
    std::string lastTool;
    std::string lastError;

    // worker 控制(自身线程访问; startPending/shutdownFlag 受 cvMtx)
    std::thread worker;
    std::mutex cvMtx;
    std::condition_variable cv;
    bool startPending = false;       // 有新指令待处理
    bool shutdownFlag = false;
    std::string pendingPrompt;

    std::atomic<int> state{(int)St::Idle};
    std::atomic<bool> cancel{false};
    std::atomic<int> step{0};
    std::chrono::steady_clock::time_point t0{};
    std::atomic<long long> elapsedMs{0};
};
Session g_s;

constexpr int kMaxEvents = 500;
constexpr size_t kToolResultMax = 16000;   // 回传模型的最大工具结果字符数
constexpr size_t kEventTextMax = 12000;    // 事件文本留存上限(UI展示用)

std::string nowTimeStr() {
    using namespace std::chrono;
    auto t = system_clock::to_time_t(system_clock::now());
    struct tm lt;
    localtime_s(&lt, &t);
    char buf[40];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d", lt.tm_hour, lt.tm_min,
             lt.tm_sec);
    return buf;
}

std::string trunc(const std::string& s, size_t maxLen) {
    if (s.size() <= maxLen) return s;
    return s.substr(0, maxLen) + "…(截断)";
}

void pushEvent(const char* type, const std::string& text,
               const std::string& imageB64Png = std::string()) {
    {
        std::lock_guard<std::mutex> lk(g_s.mtx);
        AgentEvent e;
        e.index = g_s.droppedEvents + (int)g_s.events.size();
        e.time = nowTimeStr();
        e.type = type;
        e.text = trunc(text, kEventTextMax);
        e.imageB64Png = imageB64Png;
        g_s.events.push_back(std::move(e));
        if (g_s.events.size() > (size_t)kMaxEvents) {
            size_t drop = g_s.events.size() - kMaxEvents;
            g_s.events.erase(g_s.events.begin(), g_s.events.begin() + drop);
            g_s.droppedEvents += (int)drop;
        }
        // 内存控制: 仅保留最近4张事件缩略图(旧的b64丢弃)
        int imgSeen = 0;
        for (auto it = g_s.events.rbegin(); it != g_s.events.rend(); ++it) {
            if (it->imageB64Png.empty()) continue;
            if (++imgSeen > 4) it->imageB64Png.clear();
        }
    }
}

// ── 系统提示词(中文, 面向本地小模型: 流程显式+速查表) ─────────────────────
const char* systemPrompt(bool vision) {
    static std::string s;
    s =
        "你是运行在fcc图像软件内的AI助手,通过调用工具直接操作软件完成任务。\n"
        "可用工具:\n"
        "1. fcc_rpc(domain,op,args): 调用软件内部RPC(全部功能)。常用速查:\n"
        "   - editor.new_canvas {w,h}: 新建空白画布并进入图片编辑器(系统会自动等待画布就绪)\n"
        "   - editor.draw {shape, ...}: 画图元。shape=rect{x,y,w,h}/ellipse{x,y,w,h}/"
        "circle{x,y,r}/line{x0,y0,x1,y1,width}/polyline{points,width}/polygon{points,filled:true};"
        "坐标=画布像素(左上原点); filled填充色color=\"#RRGGBB\"\n"
        "   - editor.stroke {points:[[x,y],...]}: 笔刷手绘; editor.brush 设笔刷(大小/颜色)\n"
        "   - editor.layer.add/remove/activate/move, editor.adjust{亮度对比度饱和度...},"
        " editor.filter, editor.undo/redo, editor.exit\n"
        "   - overlay.add {kind:polyline|polygon|rect|ellipse, points:[[x,y]...]}: 在图片上叠加线框(图片像素坐标)\n"
        "   - physics.set {mass:5,...}: 物理参数; ui.trigger_sync {action}: 触发界面动作\n"
        "   - log.search {q}: 搜索日志\n"
        "   - 完整接口自发现: rpc(\"app\",\"help\")\n"
        "2. lua(code): 在软件内执行lua脚本(fcc.* API)。\n";
    if (vision)
        s += "3. screenshot(max_dim): 截取当前软件界面查看效果(图片自动附到消息里); "
             "screenshot_frames(count,interval_ms,max_dim,cols): 连续多帧拼网格"
             "(观察运动/动画); cursor域(rpc): 十字定位光标 show/set/move/get,"
             "用于精准定位坐标(线框/粒子发射/图片编辑目标点)。\n";
    {
        int n = vision ? 4 : 3;
        if (g_config.llmToolFile) {
            s += std::to_string(n) +
                 ". read(path,offset,limit,max_dim)/write(path,content,append)/"
                 "grep(pattern,path,max_results): 读写/搜索文件(相对路径基于"
                 "工作目录)。read读文本行; 读图片(png/jpg等)自动降分辨率附到"
                 "消息供你看; grep递归搜索(自动ripgrep加速,首次后台安装)。\n";
            n++;
        }
        if (g_config.llmToolWeb) {
            s += std::to_string(n) +
                 ". web_search(query): 网页搜索,返回标题/链接/摘要。\n";
            n++;
            s += std::to_string(n) +
                 ". download(url,dest): 下载文件/图片到临时目录(默认)或指定"
                 "路径,返回保存路径; 图片用read查看。\n";
            n++;
        }
        if (g_config.llmToolCmd) {
            s += std::to_string(n) +
                 ". cmd(command,timeout_s): 在工作目录执行shell命令"
                 "(合并输出,默认60s超时)。\n";
        }
    }
    s +=
        "\n绘图类任务标准流程:\n"
        "① editor.new_canvas 建画布(如{w:800,h:600})\n"
        "② 用多个 editor.draw 图元(椭圆/矩形/多边形)+不同颜色组合出目标: 先大面积底色块,"
        "再五官/细节小图元; 复杂轮廓用 polygon+points 多边形顶点列表\n"
        "③ screenshot 查看效果; 不满意就 editor.undo 撤销后重画\n"
        "④ 完成后用中文简要说明画了什么\n"
        "注意: 每个工具返回JSON(含error=失败原因,失败可调整参数重试); 回答用简洁中文。";
    return s.c_str();
}

// ── 工具定义(OpenAI function calling) ──────────────────────────────────────
json toolDefs(bool vision) {
    json tools = json::array();
    // 分步构建(MSVC深层嵌套初始化列表解析有上限, 不用巨型字面量)
    {
        json params;
        params["type"] = "object";
        json props;
        props["domain"] = {{"type", "string"},
                           {"description",
                            "RPC域: editor(图片编辑) overlay(线框) physics(物理) "
                            "ui(界面动作) app(图片/自发现help) particle fbx "
                            "model media shader fs env log(日志)"}};
        props["op"] = {{"type", "string"},
                       {"description", "操作名, 如 new_canvas/draw/stroke/add/set/help"}};
        props["args"] = {{"type", "object"}, {"description", "参数对象,无参传{}"}};
        params["properties"] = std::move(props);
        params["required"] = json::array({"domain", "op"});
        json fn;
        fn["name"] = "fcc_rpc";
        fn["description"] =
            "调用fcc软件内部RPC: 打开图片/编辑画图/线框/物理/粒子/界面动作等"
            "全部功能。完整接口用 rpc(\"app\",\"help\") 自发现";
        fn["parameters"] = std::move(params);
        tools.push_back({{"type", "function"}, {"function", std::move(fn)}});
    }
    if (vision) {
        json params;
        params["type"] = "object";
        json props;
        props["max_dim"] = {{"type", "integer"},
                            {"description", "截图最长边像素,默认1024"}};
        props["include_ui"] = {{"type", "boolean"},
                               {"description",
                                "true=含全部UI面板(AI助手窗口/设置等); "
                                "默认false仅图片显示区"}};
        params["properties"] = std::move(props);
        json fn;
        fn["name"] = "screenshot";
        fn["description"] = "截取当前软件界面给模型查看(查看绘图效果/界面状态)";
        fn["parameters"] = std::move(params);
        tools.push_back({{"type", "function"}, {"function", std::move(fn)}});
        {
            json params;
            params["type"] = "object";
            json props;
            props["count"] = {{"type", "integer"},
                              {"description", "帧数2-9,默认4"}};
            props["interval_ms"] = {{"type", "integer"},
                                    {"description", "帧间隔毫秒0-5000,默认250"}};
            props["max_dim"] = {{"type", "integer"},
                                {"description", "单帧最长边256-1024,默认512"}};
            props["cols"] = {{"type", "integer"},
                             {"description", "网格列数(默认自动近方格)"}};
            props["include_ui"] = {{"type", "boolean"},
                                   {"description",
                                    "true=含全部UI面板; 默认false仅图片区"}};
            params["properties"] = std::move(props);
            json fn;
            fn["name"] = "screenshot_frames";
            fn["description"] =
                "连续截多帧拼网格图附加到消息(左上→右下按时间序), 观察"
                "运动/动画/连续变化(适合支持视频的大模型)";
            fn["parameters"] = std::move(params);
            tools.push_back({{"type", "function"}, {"function", std::move(fn)}});
        }
    }
    {
        json params;
        params["type"] = "object";
        json props;
        props["code"] = {{"type", "string"}, {"description", "lua代码"}};
        params["properties"] = std::move(props);
        params["required"] = json::array({"code"});
        json fn;
        fn["name"] = "lua";
        fn["description"] = "在fcc内执行lua脚本(fcc.* API), 返回print输出和返回值";
        fn["parameters"] = std::move(params);
        tools.push_back({{"type", "function"}, {"function", std::move(fn)}});
    }
    if (g_config.llmToolFile) {
        {
            json params;
            params["type"] = "object";
            json props;
            props["path"] = {{"type", "string"},
                             {"description", "文件路径(相对=工作目录)"}};
            props["offset"] = {{"type", "integer"}, {"description", "起始行(1起,默认1)"}};
            props["limit"] = {{"type", "integer"}, {"description", "行数(默认500)"}};
            props["max_dim"] = {{"type", "integer"},
                                {"description",
                                 "图片模式: 最长边像素(默认1024,自动降分辨率)"}};
            params["properties"] = std::move(props);
            params["required"] = json::array({"path"});
            json fn;
            fn["name"] = "read";
            fn["description"] =
                "读文本文件(返回行文本)或查看图片(png/jpg/bmp/gif/webp/tga:"
                "自动降分辨率附到消息, 需llm.vision)";
            fn["parameters"] = std::move(params);
            tools.push_back({{"type", "function"}, {"function", std::move(fn)}});
        }
        {
            json params;
            params["type"] = "object";
            json props;
            props["path"] = {{"type", "string"},
                             {"description", "文件路径(相对=工作目录; 父目录自动创建)"}};
            props["content"] = {{"type", "string"}, {"description", "完整写入内容"}};
            props["append"] = {{"type", "boolean"}, {"description", "true=追加(默认false覆盖)"}};
            params["properties"] = std::move(props);
            params["required"] = json::array({"path", "content"});
            json fn;
            fn["name"] = "write";
            fn["description"] = "写文件(整文件覆盖或末尾追加)";
            fn["parameters"] = std::move(params);
            tools.push_back({{"type", "function"}, {"function", std::move(fn)}});
        }
        {
            json params;
            params["type"] = "object";
            json props;
            props["pattern"] = {{"type", "string"}, {"description", "正则表达式(ECMAScript)"}};
            props["path"] = {{"type", "string"}, {"description", "起始文件或目录(默认工作目录)"}};
            props["max_results"] = {{"type", "integer"}, {"description", "最大匹配数(默认50)"}};
            params["properties"] = std::move(props);
            params["required"] = json::array({"pattern"});
            json fn;
            fn["name"] = "grep";
            fn["description"] = "递归正则搜索文件,返回 file:line:text 匹配列表";
            fn["parameters"] = std::move(params);
            tools.push_back({{"type", "function"}, {"function", std::move(fn)}});
        }
    }
    if (g_config.llmToolWeb) {
        json params;
        params["type"] = "object";
        json props;
        props["query"] = {{"type", "string"}, {"description", "搜索词"}};
        params["properties"] = std::move(props);
        params["required"] = json::array({"query"});
        json fn;
        fn["name"] = "web_search";
        fn["description"] = "网页搜索(DuckDuckGo),返回标题/链接/摘要列表";
        fn["parameters"] = std::move(params);
        tools.push_back({{"type", "function"}, {"function", std::move(fn)}});
        {
            json params;
            params["type"] = "object";
            json props;
            props["url"] = {{"type", "string"},
                            {"description", "http/https下载地址"}};
            props["dest"] = {{"type", "string"},
                             {"description",
                              "保存路径(可选; 空=临时目录%TEMP%\\fcc_ai, "
                              "相对=工作目录)"}};
            params["properties"] = std::move(props);
            params["required"] = json::array({"url"});
            json fn;
            fn["name"] = "download";
            fn["description"] =
                "下载文件/图片到临时目录(默认)或指定路径, 返回保存路径"
                "(上限200MB); 下载的图片用read查看";
            fn["parameters"] = std::move(params);
            tools.push_back({{"type", "function"}, {"function", std::move(fn)}});
        }
    }
    if (g_config.llmToolCmd) {
        json params;
        params["type"] = "object";
        json props;
        props["command"] = {{"type", "string"}, {"description", "shell命令(cmd.exe)"}};
        props["timeout_s"] = {{"type", "integer"}, {"description", "超时秒(5-300,默认60)"}};
        params["properties"] = std::move(props);
        params["required"] = json::array({"command"});
        json fn;
        fn["name"] = "cmd";
        fn["description"] = "在工作目录执行shell命令,返回合并输出(exit_code/output)";
        fn["parameters"] = std::move(params);
        tools.push_back({{"type", "function"}, {"function", std::move(fn)}});
    }
    return tools;
}

// ── 请求消息构建: system + 历史(历史中只保留最后一条截图, 其余剥离图省token)
std::vector<Msg> buildRequestMessages() {
    std::vector<Msg> msgs;
    Msg sys;
    sys.role = "system";
    sys.text = systemPrompt(g_config.llmVision);
    msgs.push_back(std::move(sys));
    std::lock_guard<std::mutex> lk(g_s.mtx);
    int lastImg = -1;
    for (size_t i = 0; i < g_s.history.size(); i++)
        if (!g_s.history[i].imageB64Png.empty()) lastImg = (int)i;
    msgs.reserve(msgs.size() + g_s.history.size());
    for (size_t i = 0; i < g_s.history.size(); i++) {
        Msg m = g_s.history[i];   // 拷贝(不动原历史)
        if ((int)i != lastImg) m.imageB64Png.clear();
        msgs.push_back(std::move(m));
    }
    return msgs;
}

// ── 工具执行 ────────────────────────────────────────────────────────────────

// editor.new_canvas 异步加载 → 内置等待画布就绪(免小模型反复poll)
std::string waitEditorCanvasReady() {
    for (int i = 0; i < 66 && !g_s.cancel.load(); i++) {   // 150ms×66≈10s
        const char* r = fccRpcDispatch("editor", "info", "{}");
        if (r) {
            json j = json::parse(r, nullptr, false);
            if (!j.is_discarded() && j.value("active", false) &&
                j.contains("canvas") && j["canvas"].is_array() &&
                j["canvas"].size() == 2)
                return json{{"canvas_ready", true},
                            {"canvas", j["canvas"]}}.dump();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    return json{{"canvas_ready", false},
                {"note", "canvas not ready in 10s; retry draw later"}}.dump();
}

// screenshot: 截图 → 合成user消息携带base64图(下轮请求可见; 更早截图自动剥离)
std::string toolScreenshot(const json& args) {
    if (!g_config.llmVision)
        return json{{"error", "screenshot disabled (config llm.vision=false)"}}.dump();
    int maxDim = 1024;
    if (args.contains("max_dim") && args["max_dim"].is_number())
        maxDim = args["max_dim"].get<int>();
    if (maxDim < 256) maxDim = 256;
    if (maxDim > 2048) maxDim = 2048;
    bool includeUI = args.value("include_ui", false);   // 含ImGui面板层
    std::string b64, err;
    int w = 0, h = 0;
    if (!debugServerCapturePngBase64(maxDim, b64, &w, &h, err, includeUI))
        return json{{"error", "screenshot failed: " + err}}.dump();
    // UI事件流缩略图(带图status条目; b64在事件环里限留最近4张)
    pushEvent("status", "多模态截图 " + std::to_string(w) + "x" +
                            std::to_string(h) + " 已附加", b64);
    {
        std::lock_guard<std::mutex> lk(g_s.mtx);
        Msg m;
        m.role = "user";
        m.text = "[系统] 当前界面截图 " + std::to_string(w) + "x" +
                 std::to_string(h) + " 已附上。";
        m.imageB64Png = std::move(b64);
        g_s.history.push_back(std::move(m));
    }
    return json{{"ok", true}, {"w", w}, {"h", h},
                {"note", "截图已附加,请查看"}}.dump();
}

// ── screenshot_frames: 连续截多帧拼网格图 → 多模态"视频"输入 ───────────────
// 适配支持视频/多图理解的大模型: 单图携带时间序列(左上→右下按帧序),
// 模型可观察运动/动画/连续变化。全部视觉模型可用(网格即普通图片)。
namespace {

// base64解码(RFC 4648)
std::vector<uint8_t> b64Decode(const std::string& s) {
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

// base64编码(RFC 4648)
std::string b64Encode(const std::vector<uint8_t>& d) {
    static const char* TBL =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((d.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < d.size(); i += 3) {
        uint32_t v = (uint32_t(d[i]) << 16) | (uint32_t(d[i + 1]) << 8) |
                     d[i + 2];
        out += TBL[(v >> 18) & 63];
        out += TBL[(v >> 12) & 63];
        out += TBL[(v >> 6) & 63];
        out += TBL[v & 63];
    }
    if (i + 1 == d.size()) {
        uint32_t v = uint32_t(d[i]) << 16;
        out += TBL[(v >> 18) & 63];
        out += TBL[(v >> 12) & 63];
        out += "==";
    } else if (i + 2 == d.size()) {
        uint32_t v = (uint32_t(d[i]) << 16) | (uint32_t(d[i + 1]) << 8);
        out += TBL[(v >> 18) & 63];
        out += TBL[(v >> 12) & 63];
        out += TBL[(v >> 6) & 63];
        out += "=";
    }
    return out;
}

// box缩放RGBA(区块平均; 帧统一到格子尺寸用)
void boxResizeRGBA(const std::vector<uint8_t>& src, int iw, int ih,
                   std::vector<uint8_t>& dst, int ow, int oh) {
    if (iw == ow && ih == oh) {
        dst = src;
        return;
    }
    dst.assign((size_t)ow * oh * 4, 0);
    for (int dy = 0; dy < oh; dy++) {
        int sy0 = (int)((int64_t)dy * ih / oh);
        int sy1 = (int)((int64_t)(dy + 1) * ih / oh);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int dx = 0; dx < ow; dx++) {
            int sx0 = (int)((int64_t)dx * iw / ow);
            int sx1 = (int)((int64_t)(dx + 1) * iw / ow);
            if (sx1 <= sx0) sx1 = sx0 + 1;
            uint64_t r = 0, g = 0, b = 0, n = 0;
            for (int sy = sy0; sy < sy1 && sy < ih; sy++)
                for (int sx = sx0; sx < sx1 && sx < iw; sx++) {
                    const uint8_t* p = src.data() + ((size_t)sy * iw + sx) * 4;
                    r += p[0]; g += p[1]; b += p[2]; n++;
                }
            uint8_t* d = dst.data() + ((size_t)dy * ow + dx) * 4;
            if (n) {
                d[0] = (uint8_t)(r / n);
                d[1] = (uint8_t)(g / n);
                d[2] = (uint8_t)(b / n);
                d[3] = 255;
            }
        }
    }
}

} // namespace

std::string toolScreenshotFrames(const json& args) {
    if (!g_config.llmVision)
        return json{{"error",
                     "screenshot_frames disabled (config llm.vision=false)"}}
            .dump();
    int count = args.value("count", 4);
    if (count < 2) count = 2;
    if (count > 9) count = 9;
    int intervalMs = args.value("interval_ms", 250);
    if (intervalMs < 0) intervalMs = 0;
    if (intervalMs > 5000) intervalMs = 5000;
    int maxDim = args.value("max_dim", 512);
    if (maxDim < 256) maxDim = 256;
    if (maxDim > 1024) maxDim = 1024;
    int cols = args.value("cols", 0);
    if (cols < 1 || cols > count)
        cols = (int)std::ceil(std::sqrt((double)count));   // 自动近方格
    bool includeUI = args.value("include_ui", false);   // 含ImGui面板层
    if (count * intervalMs > 15000) intervalMs = 15000 / count;
    // 逐帧采集(截图→解码RGBA→统一到首帧格子尺寸)
    std::vector<std::vector<uint8_t>> frames;
    int fw = 0, fh = 0;
    for (int i = 0; i < count; i++) {
        if (g_s.cancel.load())
            return json{{"error", "cancelled"}}.dump();
        if (i && intervalMs)
            std::this_thread::sleep_for(
                std::chrono::milliseconds(intervalMs));
        std::string b64, err;
        int w = 0, h = 0;
        if (!debugServerCapturePngBase64(maxDim, b64, &w, &h, err,
                                         includeUI))
            return json{{"error", "screenshot_frames: " + err}}.dump();
        std::vector<uint8_t> png = b64Decode(b64);
        int iw = 0, ih = 0, ic = 0;
        stbi_uc* px = stbi_load_from_memory(png.data(), (int)png.size(), &iw,
                                            &ih, &ic, 4);
        if (!px) continue;
        if (i == 0) {
            fw = iw;
            fh = ih;
        }
        std::vector<uint8_t> rgba(px, px + (size_t)iw * ih * 4);
        stbi_image_free(px);
        if (iw != fw || ih != fh)
            boxResizeRGBA(rgba, iw, ih, rgba, fw, fh);   // 统一格子
        frames.push_back(std::move(rgba));
    }
    if (frames.empty() || fw <= 0 || fh <= 0)
        return json{{"error", "screenshot_frames: no frame captured"}}.dump();
    // 拼网格(左上→右下按时间序; 格间1px深灰线)
    int n = (int)frames.size();
    int rows = (n + cols - 1) / cols;
    int gw = cols * fw + (cols - 1);
    int gh = rows * fh + (rows - 1);
    std::vector<uint8_t> grid((size_t)gw * gh * 4, 0);
    for (size_t o = 0; o + 3 < grid.size(); o += 4) {
        grid[o] = 40; grid[o + 1] = 40; grid[o + 2] = 44; grid[o + 3] = 255;
    }
    for (int i = 0; i < n; i++) {
        int gx = (i % cols) * (fw + 1);
        int gy = (i / cols) * (fh + 1);
        for (int y = 0; y < fh; y++)
            memcpy(grid.data() + ((size_t)(gy + y) * gw + gx) * 4,
                   frames[i].data() + (size_t)y * fw * 4, (size_t)fw * 4);
    }
    std::vector<uint8_t> png;
    if (!debugServerEncodePngRgba(grid, gw, gh, &png))
        return json{{"error", "screenshot_frames: png encode failed"}}.dump();
    std::string b64 = b64Encode(png);
    pushEvent("status",
              "多帧 " + std::to_string(n) + " 张(" + std::to_string(cols) +
                  "x" + std::to_string(rows) + ") 已附加",
              b64);
    {
        std::lock_guard<std::mutex> lk(g_s.mtx);
        Msg m;
        m.role = "user";
        m.text = "[系统] 连续" + std::to_string(n) + "帧截图(间隔" +
                 std::to_string(intervalMs) + "ms, " + std::to_string(cols) +
                 "x" + std::to_string(rows) + "网格, 左上→右下按时间序)已附上。";
        m.imageB64Png = std::move(b64);
        g_s.history.push_back(std::move(m));
    }
    return json{{"ok", true},
                {"frames", n},
                {"cols", cols},
                {"rows", rows},
                {"w", gw},
                {"h", gh},
                {"interval_ms", intervalMs},
                {"note", "多帧按时间序左上→右下, 适合观察运动/动画/连续变化"}}
        .dump();
}

// lua: luaExec 异步入队 + poll 等待(30s; 异己任务结果转存 stash)
std::string toolLua(const json& args) {
    std::string code = args.value("code", "");
    if (code.empty()) return json{{"error", "lua: empty code"}}.dump();
    int64_t taskId = plugins().luaExec(code.c_str());
    if (taskId <= 0)
        return json{{"error",
                     "lua plugin not ready (fcc_lua_plugin.dll missing)"}}.dump();
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::seconds(30);
    char buf[65536];
    while (true) {
        if (g_s.cancel.load()) {
            // 任务继续在lua worker跑(结果无人认领可接受); 直接返回取消
            return json{{"error", "cancelled"}}.dump();
        }
        int64_t rid = plugins().luaPoll(buf, sizeof(buf));
        if (rid == taskId) {
            std::string result(buf);
            size_t epos = result.find("[LUA_ERROR: ");
            if (epos != std::string::npos)
                return json{{"error", result.substr(epos + 12, result.size() - epos - 13)},
                            {"output", result.substr(0, epos)}}.dump();
            return json{{"ok", true}, {"output", std::move(result)}}.dump();
        }
        if (rid > 0)
            debugServerStashLuaResult(rid, buf);   // 别的任务的结果 → 归还
        if (std::chrono::steady_clock::now() >= deadline)
            return json{{"error", "lua timeout (30s)"}}.dump();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

// ── 文件/网页/命令工具(read/write/grep/web_search/cmd) ─────────────────────

std::wstring utf8ToW(const std::string& s) {
    if (s.empty()) return {};
    int wl = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(),
                                 nullptr, 0);
    if (wl <= 0) return {};
    std::wstring w((size_t)wl, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), wl);
    return w;
}

// 控制台输出(GBK 936) → UTF-8
std::string ansiToUtf8(const std::string& s) {
    if (s.empty()) return s;
    int wl = MultiByteToWideChar(936, 0, s.data(), (int)s.size(), nullptr, 0);
    if (wl <= 0) return s;
    std::wstring w((size_t)wl, L'\0');
    MultiByteToWideChar(936, 0, s.data(), (int)s.size(), w.data(), wl);
    int ul = WideCharToMultiByte(CP_UTF8, 0, w.data(), wl, nullptr, 0,
                                 nullptr, nullptr);
    if (ul <= 0) return s;
    std::string u((size_t)ul, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), wl, u.data(), ul, nullptr,
                        nullptr);
    return u;
}

// 工作目录: 配置优先; 空=当前图片所在目录; 再退回空(=进程当前目录)
std::string workDir() {
    if (!g_config.llmWorkDir.empty()) return g_config.llmWorkDir;
    std::string src = g_viewer.currentSource;
    if (src.empty()) return {};
    size_t p = src.find_last_of("\\/");
    return p == std::string::npos ? std::string() : src.substr(0, p);
}

// 相对路径 → 基于工作目录的绝对路径
std::string resolveUnderWorkDir(const std::string& p) {
    namespace fs = std::filesystem;
    if (p.size() >= 2 &&
        ((p[0] >= 'a' && p[0] <= 'z') || (p[0] >= 'A' && p[0] <= 'Z')) &&
        p[1] == ':')
        return p;   // 盘符绝对路径
    if (!p.empty() && (p[0] == '\\' || p[0] == '/')) return p;
    std::string wd = workDir();
    if (wd.empty() || p.empty()) return p;
    return (fs::path(wd) / p).lexically_normal().string();
}

bool looksBinary(const std::string& head) {
    return head.find('\0') != std::string::npos;
}

// read: 读文本文件(行范围; 二进制报错; 输出截断32KB)
// 图片格式magic检测(PNG/JPEG/GIF/BMP/WEBP/TIFF; stb可解码的常见集)
static bool isImageMagic(const std::string& head) {
    auto has = [&](size_t off, const char* p, size_t n) {
        return head.size() >= off + n && memcmp(head.data() + off, p, n) == 0;
    };
    if (has(0, "\x89PNG", 4)) return true;                    // PNG
    if (has(0, "\xFF\xD8\xFF", 3)) return true;               // JPEG
    if (has(0, "GIF8", 4)) return true;                       // GIF
    if (has(0, "BM", 2)) return true;                         // BMP
    if (has(0, "RIFF", 4) && has(8, "WEBP", 4)) return true;  // WEBP
    if (has(0, "II*\x00", 4) || has(0, "MM\x00*", 4)) return true;  // TIFF
    return false;
}

std::string toolRead(const json& args) {
    std::string path = resolveUnderWorkDir(args.value("path", ""));
    if (path.empty()) return json{{"error", "read: need path"}}.dump();
    // ── 图片文件 → 多模态输入(自动降分辨率, 附到消息; 需llm.vision) ──
    {
        std::ifstream pf(path, std::ios::binary);
        if (!pf) return json{{"error", "read: cannot open " + path}}.dump();
        std::string head(16, '\0');
        pf.read(head.data(), 16);
        head.resize((size_t)pf.gcount());
        if (isImageMagic(head)) {
            if (!g_config.llmVision)
                return json{{"error",
                             "read: 图片查看需开启多模态(设置 llm.vision=true)"},
                            {"path", path}}
                    .dump();
            std::error_code ec;
            uintmax_t sz = std::filesystem::file_size(path, ec);
            if (!ec && sz > 64ull * 1024 * 1024)
                return json{{"error", "read: 图片超64MB拒绝读取"},
                            {"path", path}}
                    .dump();
            int maxDim = 1024;
            if (args.contains("max_dim") && args["max_dim"].is_number())
                maxDim = args["max_dim"].get<int>();
            if (maxDim < 256) maxDim = 256;
            if (maxDim > 2048) maxDim = 2048;
            // 宽字符路径(中文路径零乱码); box降采样≤maxDim → PNG → base64
            std::string b64, err;
            int w = 0, h = 0;
            if (!debugServerImageFileToPngBase64(utf8ToW(path), maxDim, b64,
                                                 &w, &h, err))
                return json{{"error", "read: " + err}, {"path", path}}.dump();
            pushEvent("status",
                      "图片已读取 " + std::to_string(w) + "x" +
                          std::to_string(h) + " 已附加",
                      b64);
            {
                std::lock_guard<std::mutex> lk(g_s.mtx);
                Msg m;
                m.role = "user";
                m.text = "[系统] 硬盘图片 " + path + " (" +
                         std::to_string(w) + "x" + std::to_string(h) +
                         ", 已降采样) 已附上。";
                m.imageB64Png = std::move(b64);
                g_s.history.push_back(std::move(m));
            }
            return json{{"ok", true},
                        {"image_attached", true},
                        {"path", path},
                        {"w", w},
                        {"h", h},
                        {"note", "图片已附加,请查看"}}
                .dump();
        }
    }
    int offset = args.value("offset", 1);
    int limit = args.value("limit", 500);
    if (offset < 1) offset = 1;
    if (limit < 1) limit = 1;
    if (limit > 3000) limit = 3000;
    std::ifstream f(path, std::ios::binary);
    if (!f) return json{{"error", "read: cannot open " + path}}.dump();
    std::string head(4096, '\0');
    f.read(head.data(), 4096);
    head.resize((size_t)f.gcount());
    if (looksBinary(head))
        return json{{"error", "read: binary file"}, {"path", path}}.dump();
    f.clear();
    f.seekg(0);
    std::string line, content;
    int shown = 0, total = 0;
    const size_t contentMax = 32000;
    while (std::getline(f, line)) {
        total++;
        if (total < offset || shown >= limit) continue;
        if (line.size() > 500) line = line.substr(0, 500) + "…";
        if (content.size() + line.size() + 1 > contentMax) {
            content += "…(超出32KB截断)";
            break;
        }
        content += line;
        content += '\n';
        shown++;
    }
    return json{{"path", path},
                {"total_lines", total},
                {"shown_lines", shown},
                {"content", content}}.dump();
}

// write: 写文件(默认覆盖; append=true追加; 自动建父目录)
std::string toolWrite(const json& args) {
    std::string path = resolveUnderWorkDir(args.value("path", ""));
    if (path.empty()) return json{{"error", "write: need path"}}.dump();
    if (!args.contains("content") || !args["content"].is_string())
        return json{{"error", "write: need content(string)"}}.dump();
    std::string content = args["content"].get<std::string>();
    bool append = args.value("append", false);
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path parent = fs::path(path).parent_path();
    if (!parent.empty() && !fs::exists(parent))
        fs::create_directories(parent, ec);
    std::ofstream f(path,
                    append ? std::ios::app : std::ios::trunc);
    if (!f) return json{{"error", "write: cannot open " + path}}.dump();
    f.write(content.data(), (std::streamsize)content.size());
    bool ok = f.good();
    f.close();
    if (!ok) return json{{"error", "write: write failed " + path}}.dump();
    return json{{"ok", true},
                {"path", path},
                {"bytes", content.size()},
                {"append", append}}.dump();
}

// ── ripgrep: 自动异步下载安装 + 使用(grep提速) ──────────────────────────────
// 安装位置优先 exeDir\tools\rg.exe(随软件), 失败回退 %TEMP%\fcc_ai\rg.exe。
// 状态: 0=未尝试 1=下载安装中 2=本地点成功 3=失败(本会话不再试)
//       4=系统PATH内已有rg(优先直接用, 不下载)
static std::atomic<int> g_rgState{0};

static std::wstring exeDirW() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L".";
    std::wstring p(buf, n);
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? L"." : p.substr(0, s);
}

static std::wstring tempAiDirW() {   // %TEMP%\fcc_ai(下载/解压工作区)
    wchar_t buf[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, buf);
    std::wstring t = (n > 0 && n < MAX_PATH) ? std::wstring(buf, n) : L".";
    return t + L"\\fcc_ai";
}

// rg.exe完整路径(存在才返回非空; 查找顺序: PATH(裸名,状态4) → exeDir\tools
// → %TEMP%\fcc_ai)。返回裸名"rg"时由CreateProcess按PATH解析。
static std::wstring rgExePath() {
    if (g_rgState.load() == 4) return L"rg";   // PATH内已有, 直接用
    if (g_rgState.load() == 1) return {};      // 安装中不半用
    std::error_code ec;
    std::wstring p = exeDirW() + L"\\tools\\rg.exe";
    if (std::filesystem::exists(p, ec)) return p;
    p = tempAiDirW() + L"\\rg.exe";
    if (std::filesystem::exists(p, ec)) return p;
    return {};
}

// cmd.exe命令行参数转义(双引号包裹, 内部" → \")
static std::wstring escapeCmdArg(const std::string& utf8) {
    std::string e;
    for (char c : utf8) {
        if (c == '"') e += "\\\"";
        else e += c;
    }
    return L"\"" + utf8ToW(e) + L"\"";
}

// 后台线程: 先探测PATH内rg(已装直接用不下载) → 否则下载官方zip →
// 系统tar解压 → 拷rg.exe到位
static void installRipgrepThread() {
    // ① PATH探测(风主指示): `rg --version` 退出码0 = PATH内可用
    {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::wstring probe = L"rg.exe --version";
        std::vector<wchar_t> cmd(probe.begin(), probe.end());
        cmd.push_back(L'\0');
        SECURITY_ATTRIBUTES sa{(DWORD)sizeof(sa), nullptr, TRUE};
        HANDLE rPipe = nullptr, wPipe = nullptr;
        bool found = false;
        if (CreatePipe(&rPipe, &wPipe, &sa, 4096)) {
            SetHandleInformation(rPipe, HANDLE_FLAG_INHERIT, 0);
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdOutput = si.hStdError = wPipe;
            if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                               CREATE_NO_WINDOW, nullptr, nullptr, &si,
                               &pi)) {
                CloseHandle(wPipe);
                char scrap[256];
                DWORD got = 0;
                while (ReadFile(rPipe, scrap, sizeof(scrap), &got, nullptr) &&
                       got > 0) {}
                DWORD code = 1;
                GetExitCodeProcess(pi.hProcess, &code);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                found = (code == 0);
            } else {
                CloseHandle(wPipe);
            }
            CloseHandle(rPipe);
        }
        if (found) {
            g_rgState.store(4);
            dbgPrint("[llm] 检测到PATH内ripgrep, 直接启用(不下载)\n");
            return;
        }
    }
    // ② 下载官方zip → tar解压 → 拷贝
    namespace fs = std::filesystem;
    std::error_code ec;
    std::wstring dir = tempAiDirW();
    fs::create_directories(dir, ec);
    std::wstring zip = dir + L"\\rg.zip";
    DeleteFileW(zip.c_str());
    const char* url =
        "https://github.com/BurntSushi/ripgrep/releases/download/14.1.1/"
        "ripgrep-14.1.1-x86_64-pc-windows-msvc.zip";
    std::atomic<bool> cancel{false};
    if (!net::downloadToFile(url, zip, 180000, {}, &cancel)) {
        dbgPrint("[llm] ripgrep下载失败\n");
        g_rgState.store(3);
        return;
    }
    // 解压(Win10 1803+自带tar支持zip): tar -xf rg.zip -C <dir>
    std::wstring extDir = dir + L"\\rg_ext";
    fs::remove_all(extDir, ec);
    fs::create_directories(extDir, ec);
    std::wstring tarCmd = L"tar.exe -xf \"" + zip + L"\" -C \"" + extDir + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd(tarCmd.begin(), tarCmd.end());
    cmd.push_back(L'\0');
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (!ok) {
        g_rgState.store(3);
        return;
    }
    WaitForSingleObject(pi.hProcess, 60000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    // 拷贝rg.exe → exeDir\tools\(只读则回退temp)
    std::wstring src = extDir +
                       L"\\ripgrep-14.1.1-x86_64-pc-windows-msvc\\rg.exe";
    if (!fs::exists(src, ec)) {
        g_rgState.store(3);
        return;
    }
    std::wstring dst = exeDirW() + L"\\tools";
    fs::create_directories(dst, ec);
    dst += L"\\rg.exe";
    if (!CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
        dst = dir + L"\\rg.exe";   // exe目录只读 → 回退temp
        if (!CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
            g_rgState.store(3);
            return;
        }
    }
    fs::remove_all(extDir, ec);
    DeleteFileW(zip.c_str());
    g_rgState.store(2);
    dbgPrint("[llm] ripgrep安装完成: 已自动启用加速grep\n");
}

static void ensureRipgrepAsync() {
    int expect = 0;
    if (g_rgState.compare_exchange_strong(expect, 1))
        fcc::threads::spawn("llm/ripgrep-install", installRipgrepThread);   // #3115: 命名注册（下载/解压IO，退出屏障兜底回收）
}

// 调用rg搜索(--json事件流; Windows盘符路径无冒号歧义)。
// 返回true=已产出结果JSON; false=rg不可用/出错(调用方回退内置实现)
static bool runRipgrep(const std::string& pat, const std::string& start,
                       int maxResults, std::string& outJson) {
    std::wstring rg = rgExePath();
    if (rg.empty()) return false;
    std::wstring wcmd = L"\"" + rg + L"\" --json --no-messages -m " +
                        std::to_wstring(maxResults) + L" -e " +
                        escapeCmdArg(pat) + L" " + escapeCmdArg(start);
    std::wstring wcwd = utf8ToW(workDir());
    SECURITY_ATTRIBUTES sa{(DWORD)sizeof(sa), nullptr, TRUE};
    HANDLE rPipe = nullptr, wPipe = nullptr;
    if (!CreatePipe(&rPipe, &wPipe, &sa, 1024 * 1024)) return false;
    SetHandleInformation(rPipe, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wPipe;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd(wcmd.begin(), wcmd.end());
    cmd.push_back(L'\0');
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr,
                             wcwd.empty() ? nullptr : wcwd.c_str(), &si, &pi);
    CloseHandle(wPipe);
    if (!ok) {
        CloseHandle(rPipe);
        return false;
    }
    ULONGLONG deadline = GetTickCount64() + 30000;   // 30s上限
    bool timedOut = false;
    while (true) {
        DWORD wr = WaitForSingleObject(pi.hProcess, 200);
        if (wr == WAIT_OBJECT_0) break;
        if (g_s.cancel.load() || GetTickCount64() > deadline) {
            TerminateProcess(pi.hProcess, 1);
            timedOut = true;
            break;
        }
    }
    std::string out;
    char buf[8192];
    DWORD n = 0;
    while (ReadFile(rPipe, buf, sizeof(buf), &n, nullptr) && n > 0) {
        out.append(buf, n);
        if (out.size() > 256 * 1024) break;
    }
    CloseHandle(rPipe);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (timedOut || code == 2) return false;   // 超时/rg错误(如非法regex)→回退
    // 解析--json行流: {"type":"match","data":{"path":{"text":..},"line_number":..,"lines":{"text":..}}}
    json matches = json::array();
    size_t pos = 0;
    while (matches.size() < (size_t)maxResults) {
        size_t e = out.find('\n', pos);
        if (e == std::string::npos) break;
        std::string line = out.substr(pos, e - pos);
        pos = e + 1;
        if (line.empty() || line[0] != '{') continue;
        json ev = json::parse(line, nullptr, false);
        if (ev.is_discarded() || ev.value("type", "") != "match") continue;
        const json& d = ev["data"];
        if (!d.contains("path") || !d.contains("line_number")) continue;
        std::string fpath = d["path"].value("text", "");
        std::string text = d["lines"].value("text", "");
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
            text.pop_back();
        if (text.size() > 400) text = text.substr(0, 400) + "…";
        matches.push_back({{"file", fpath},
                           {"line", d["line_number"].get<int>()},
                           {"text", text}});
    }
    json r;
    r["matches"] = std::move(matches);
    r["engine"] = "ripgrep";
    outJson = r.dump();
    return true;
}

// grep: 递归正则搜索(ripgrep优先自动安装; 内置回退; 跳过.git/build与二进制)
std::string toolGrep(const json& args) {
    std::string pat = args.value("pattern", "");
    if (pat.empty()) return json{{"error", "grep: need pattern"}}.dump();
    std::regex re;
    try {
        re.assign(pat, std::regex::ECMAScript);
    } catch (const std::regex_error& e) {
        return json{{"error", std::string("grep: bad regex: ") + e.what()}}
            .dump();
    }
    std::string start = resolveUnderWorkDir(args.value("path", "."));
    if (start.empty()) start = ".";
    int maxResults = args.value("max_results", 50);
    if (maxResults < 1) maxResults = 1;
    if (maxResults > 200) maxResults = 200;
    // ripgrep优先(快数十倍; 首次后台自动下载安装, 本次回退内置)
    {
        std::string rgJson;
        if (runRipgrep(pat, start, maxResults, rgJson)) return rgJson;
    }
    bool installing = false;
    if (rgExePath().empty() && g_rgState.load() == 0) {
        ensureRipgrepAsync();
        installing = true;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(start))
        return json{{"error", "grep: path not found " + start}}.dump();

    json matches = json::array();
    auto grepFile = [&](const fs::path& p) -> bool {   // false=已达上限
        std::ifstream f(p, std::ios::binary);
        if (!f) return true;
        std::string head(2048, '\0');
        f.read(head.data(), 2048);
        head.resize((size_t)f.gcount());
        if (looksBinary(head)) return true;
        f.clear();
        f.seekg(0);
        std::string line;
        int ln = 0;
        while (std::getline(f, line)) {
            ln++;
            if (!std::regex_search(line, re)) continue;
            if (line.size() > 400) line = line.substr(0, 400) + "…";
            matches.push_back(
                {{"file", p.string()}, {"line", ln}, {"text", line}});
            if ((int)matches.size() >= maxResults) return false;
        }
        return true;
    };
    if (fs::is_regular_file(start)) {
        grepFile(fs::path(start));
    } else {
        static const char* kSkipDirs[] = {".git",  "build", "node_modules",
                                          ".vs",   ".peng", "__pycache__"};
        int files = 0;
        bool truncated = false;
        for (fs::recursive_directory_iterator it(
                 start, fs::directory_options::skip_permission_denied, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) break;
            if (it->is_directory(ec)) {
                std::string name = it->path().filename().string();
                for (const char* d : kSkipDirs)
                    if (name == d) {
                        it.disable_recursion_pending();
                        break;
                    }
                continue;
            }
            if (!it->is_regular_file(ec)) continue;
            if (++files > 5000) {
                truncated = true;
                break;
            }
            auto fsize = it->file_size(ec);
            if (ec || fsize > 4 * 1024 * 1024) continue;
            if (!grepFile(it->path())) break;
            if (g_s.cancel.load()) break;
        }
        int cnt = (int)matches.size();
        json r{{"matches", std::move(matches)},
               {"count", cnt},
               {"files_scanned", files},
               {"truncated", truncated}};
        if (installing)
            r["note"] = "ripgrep后台下载安装中, 完成后自动启用加速";
        return r.dump();
    }
    int cnt = (int)matches.size();
    json r{{"matches", std::move(matches)},
           {"count", cnt},
           {"files_scanned", 1}};
    if (installing)
        r["note"] = "ripgrep后台下载安装中, 完成后自动启用加速";
    return r.dump();
}

// 系统默认区域名(如 "zh-CN"/"zh-Hans-CN"; 失败返回 "")
static std::string sysLocaleName() {
    wchar_t name[LOCALE_NAME_MAX_LENGTH] = {};
    if (GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH) == 0)
        return "";
    std::string s;
    for (wchar_t* p = name; *p; ++p) s += (char)*p;   // locale 名均为 ASCII
    return s;
}

// web_search: Bing html版(无需key) → title/url/snippet
// 地区分流(风主令#12409): 系统区域国家码=CN → cn.bing.com(mkt=zh-CN);
// 其他地区 → www.bing.com 国际版(不加mkt, 按IP/Accept-Language自适应)
std::string toolWebSearch(const json& args) {
    std::string q = args.value("query", "");
    if (q.empty()) return json{{"error", "web_search: need query"}}.dump();
    static const char* hex = "0123456789ABCDEF";
    std::string enc;
    for (unsigned char c : q) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            enc += (char)c;
        else if (c == ' ')
            enc += '+';
        else {
            enc += '%';
            enc += hex[c >> 4];
            enc += hex[c & 15];
        }
    }
    net::HttpHeaders hdr;
    hdr.push_back({"User-Agent",
                   "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                   "AppleWebKit/537.36 (KHTML, like Gecko)"});
    const std::string loc = sysLocaleName();   // "" → 兜底 en-US
    const bool mainlandCN =
        loc.size() >= 3 && _stricmp(loc.c_str() + loc.size() - 3, "-CN") == 0;
    const std::string al = loc.empty()
        ? std::string("en-US,en;q=0.9")
        : loc + "," + loc.substr(0, loc.find('-')) + ";q=0.9,en;q=0.8";
    hdr.push_back({"Accept-Language", al});
    // noProxy直连避免代理出口被Bing降级为推荐流
    net::HttpResult r = net::get(
        (mainlandCN ? std::string("https://cn.bing.com/search?q=") + enc +
                          "&mkt=zh-CN&count=10"
                    : std::string("https://www.bing.com/search?q=") + enc +
                          "&count=10"),
        hdr, 15000, &g_s.cancel, /*noProxy=*/true);
    if (!r.ok())
        return json{{"error", "web_search: HTTP " + std::to_string(r.status) +
                                  " err=" + std::to_string(r.err) +
                                  " (网络不通或被拦截)"}}.dump();
    // 解析 Bing 结果块: <li class="b_algo">内 <h2><a href>标题</a></h2> + 首个<p>摘要
    auto decodeEntities = [](std::string s) {
        auto appendUtf8 = [](std::string& out, unsigned cp) {
            if (cp < 0x80) {
                out += (char)cp;
            } else if (cp < 0x800) {
                out += (char)(0xC0 | (cp >> 6));
                out += (char)(0x80 | (cp & 0x3F));
            } else if (cp < 0x10000) {
                out += (char)(0xE0 | (cp >> 12));
                out += (char)(0x80 | ((cp >> 6) & 0x3F));
                out += (char)(0x80 | (cp & 0x3F));
            } else {
                out += (char)(0xF0 | (cp >> 18));
                out += (char)(0x80 | ((cp >> 12) & 0x3F));
                out += (char)(0x80 | ((cp >> 6) & 0x3F));
                out += (char)(0x80 | (cp & 0x3F));
            }
        };
        std::string out;
        for (size_t i = 0; i < s.size(); i++) {
            if (s[i] != '&') {
                out += s[i];
                continue;
            }
            // 数字实体 &#123; / &#x1F600; 通用解码
            if (s.compare(i, 2, "&#") == 0) {
                size_t semi = s.find(';', i);
                if (semi != std::string::npos && semi - i <= 12) {
                    std::string ent = s.substr(i + 2, semi - i - 2);
                    int base = 10;
                    if (!ent.empty() && (ent[0] == 'x' || ent[0] == 'X')) {
                        base = 16;
                        ent = ent.substr(1);
                    }
                    char* endp = nullptr;
                    long cp = strtol(ent.c_str(), &endp, base);
                    if (endp && *endp == '\0' && cp > 0 && cp < 0x110000) {
                        appendUtf8(out, (unsigned)cp);
                        i = semi;
                        continue;
                    }
                }
                out += s[i];
                continue;
            }
            if (s.compare(i, 5, "&amp;") == 0) {
                out += '&';
                i += 4;
            } else if (s.compare(i, 4, "&lt;") == 0) {
                out += '<';
                i += 3;
            } else if (s.compare(i, 4, "&gt;") == 0) {
                out += '>';
                i += 3;
            } else if (s.compare(i, 6, "&quot;") == 0) {
                out += '"';
                i += 5;
            } else if (s.compare(i, 6, "&#x27;") == 0) {
                out += '\'';
                i += 5;
            } else if (s.compare(i, 5, "&#39;") == 0) {
                out += '\'';
                i += 4;
            } else if (s.compare(i, 6, "&nbsp;") == 0) {
                out += ' ';
                i += 5;
            } else if (s.compare(i, 5, "&ensp;") == 0) {
                out += ' ';
                i += 4;
            } else if (s.compare(i, 5, "&emsp;") == 0) {
                out += ' ';
                i += 4;
            } else if (s.compare(i, 7, "&middot;") == 0) {
                out += "·";
                i += 6;
            } else if (s.compare(i, 7, "&hellip;") == 0) {
                out += "…";
                i += 6;
            } else if (s.compare(i, 6, "&mdash;") == 0) {
                out += "—";
                i += 5;
            } else if (s.compare(i, 6, "&ndash;") == 0) {
                out += "–";
                i += 5;
            } else if (s.compare(i, 7, "&ldquo;") == 0) {
                out += "“";
                i += 6;
            } else if (s.compare(i, 7, "&rdquo;") == 0) {
                out += "”";
                i += 6;
            } else
                out += s[i];
        }
        return out;
    };
    auto stripTags = [](const std::string& html) {
        std::string text;
        for (size_t i = 0; i < html.size(); i++) {
            if (html[i] == '<') {
                size_t gt = html.find('>', i);
                if (gt == std::string::npos) break;
                i = gt;
            } else
                text += html[i];
        }
        return text;
    };
    const std::string& h = r.body;
    json results = json::array();
    size_t pos = 0;
    while (results.size() < 10) {
        size_t li = h.find("class=\"b_algo\"", pos);
        if (li == std::string::npos) break;
        size_t liEnd = h.find("</li>", li);
        if (liEnd == std::string::npos) break;
        pos = liEnd + 5;
        std::string block = h.substr(li, liEnd - li);
        size_t h2 = block.find("<h2");
        if (h2 == std::string::npos) continue;
        size_t aTag = block.find("<a ", h2);
        if (aTag == std::string::npos) continue;
        size_t href0 = block.find("href=\"", aTag);
        if (href0 == std::string::npos) continue;
        href0 += 6;
        size_t href1 = block.find('"', href0);
        size_t aEnd = block.find("</a>", href0);
        if (href1 == std::string::npos || aEnd == std::string::npos) continue;
        std::string url = block.substr(href0, href1 - href0);
        std::string title = decodeEntities(
            stripTags(block.substr(aTag, aEnd + 4 - aTag)));
        if (title.empty() || url.empty()) continue;
        size_t p0 = block.find("<p", aEnd);
        std::string snippet;
        if (p0 != std::string::npos) {
            size_t pEnd = block.find("</p>", p0);
            if (pEnd != std::string::npos)
                snippet = decodeEntities(
                    stripTags(block.substr(p0, pEnd + 4 - p0)));
        }
        json item;
        item["title"] = trunc(title, 300);
        item["url"] = url;
        if (!snippet.empty()) item["snippet"] = trunc(snippet, 400);
        results.push_back(std::move(item));
    }
    if (results.empty())
        return json{{"error", "web_search: no results (网络不可达或页面格式变化)"},
                    {"body_head", trunc(r.body, 400)}}
            .dump();
    return json{{"results", std::move(results)}}.dump();
}

// download: 下载文件(图片等资源)到临时目录(默认)或指定路径
std::string toolDownload(const json& args) {
    std::string url = args.value("url", "");
    if (url.empty()) return json{{"error", "download: need url"}}.dump();
    if (url.compare(0, 7, "http://") != 0 && url.compare(0, 8, "https://") != 0)
        return json{{"error", "download: url须为http/https"}}.dump();
    namespace fs = std::filesystem;
    std::error_code ec;
    std::wstring destW;
    std::string destUtf8 = args.value("dest", "");
    if (destUtf8.empty()) {
        // 默认: %TEMP%\fcc_ai\<URL文件名>(去query; 非法字符替换; 空则时间戳名)
        std::string name = url;
        size_t q = name.find_first_of("?#");
        if (q != std::string::npos) name = name.substr(0, q);
        size_t s = name.find_last_of('/');
        if (s != std::string::npos) name = name.substr(s + 1);
        std::string clean;
        for (char c : name)
            clean += (c == '\\' || c == ':' || c == '*' || c == '?' ||
                              c == '"' || c == '<' || c == '>' || c == '|')
                         ? '_'
                         : c;
        if (clean.size() > 120) clean = clean.substr(clean.size() - 120);
        if (clean.empty()) {
            char ts[32];
            time_t now = time(nullptr);
            struct tm lt;
            localtime_s(&lt, &now);
            strftime(ts, sizeof(ts), "download_%H%M%S.bin", &lt);
            clean = ts;
        }
        destW = tempAiDirW() + L"\\" + utf8ToW(clean);
        destUtf8 = clean;
    } else {
        destUtf8 = resolveUnderWorkDir(destUtf8);   // 相对=工作目录
        destW = utf8ToW(destUtf8);
    }
    fs::path parent = fs::path(destW).parent_path();
    if (!parent.empty()) fs::create_directories(parent, ec);
    // 200MB上限(分块回调检查; 够图片/模型清单等资源)
    constexpr uint64_t kMaxBytes = 200ull * 1024 * 1024;
    std::atomic<bool> cancel{false};
    auto progress = [&](uint64_t got, uint64_t total) {
        if (got > kMaxBytes || (total > 0 && total > kMaxBytes))
            cancel.store(true);
    };
    ULONGLONG t0 = GetTickCount64();
    if (!net::downloadToFile(url, destW, 300000, progress, &cancel)) {
        if (cancel.load()) {
            fs::remove(destW, ec);
            return json{{"error", "download: 超200MB上限已中止"},
                        {"url", url}}
                .dump();
        }
        return json{{"error", "download: 失败(网络不可达/404/超时300s)"},
                    {"url", url}}
            .dump();
    }
    uintmax_t sz = fs::file_size(destW, ec);
    double sec = (GetTickCount64() - t0) / 1000.0;
    pushEvent("status",
              "已下载 " + std::to_string((unsigned long long)sz) + "字节 → " +
                  destUtf8);
    return json{{"ok", true},
                {"url", url},
                {"path", destUtf8},
                {"bytes", (unsigned long long)(ec ? 0 : sz)},
                {"seconds", sec},
                {"note", "图片可用read工具查看(自动降分辨率附加到消息)"}}
        .dump();
}

// cmd: 执行shell命令(cwd=工作目录; 合并stderr; 超时/取消可终止)
std::string toolCmd(const json& args) {
    std::string cmd = args.value("command", "");
    if (cmd.empty()) return json{{"error", "cmd: need command"}}.dump();
    int timeoutS = args.value("timeout_s", 60);
    if (timeoutS < 5) timeoutS = 5;
    if (timeoutS > 300) timeoutS = 300;

    std::wstring wcmd = utf8ToW("cmd.exe /c " + cmd + " 2>&1");
    std::wstring wcwd = utf8ToW(workDir());
    SECURITY_ATTRIBUTES sa{(DWORD)sizeof(sa), nullptr, TRUE};
    HANDLE rPipe = nullptr, wPipe = nullptr;
    if (!CreatePipe(&rPipe, &wPipe, &sa, 1024 * 1024))   // 1MB防写满死锁
        return json{{"error", "cmd: CreatePipe failed"}}.dump();
    // 非阻塞读模式: 等待循环内排空管道, 防子进程输出>1MB写满阻塞(假死至超时)
    DWORD pipeMode = PIPE_NOWAIT;
    SetNamedPipeHandleState(rPipe, &pipeMode, nullptr, nullptr);
    SetHandleInformation(rPipe, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wPipe;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdline(wcmd.begin(), wcmd.end());
    cmdline.push_back(L'\0');
    BOOL okc = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                              CREATE_NO_WINDOW, nullptr,
                              wcwd.empty() ? nullptr : wcwd.c_str(), &si,
                              &pi);
    CloseHandle(wPipe);   // 关父进程写端 → 子退出后读端EOF
    if (!okc) {
        CloseHandle(rPipe);
        return json{{"error", "cmd: CreateProcess failed err=" +
                                  std::to_string(GetLastError())}}
            .dump();
    }
    ULONGLONG deadline = GetTickCount64() + (ULONGLONG)timeoutS * 1000;
    bool timedOut = false;
    std::string out;
    char buf[8192];
    while (true) {
        DWORD wr = WaitForSingleObject(pi.hProcess, 200);
        if (wr == WAIT_OBJECT_0) break;
        // 等待间隙排空管道(非阻塞), 防输出超缓冲写满假死
        DWORD n2 = 0;
        while (ReadFile(rPipe, buf, sizeof(buf), &n2, nullptr) && n2 > 0) {
            out.append(buf, n2);
            if (out.size() > 256 * 1024) break;
        }
        if (g_s.cancel.load() || GetTickCount64() > deadline) {
            TerminateProcess(pi.hProcess, 1);
            timedOut = true;
            break;
        }
    }
    DWORD n = 0;
    while (ReadFile(rPipe, buf, sizeof(buf), &n, nullptr) && n > 0) {
        out.append(buf, n);
        if (out.size() > 256 * 1024) {
            out += "\n…(输出超256KB截断)";
            break;
        }
    }
    CloseHandle(rPipe);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (g_s.cancel.load()) return json{{"error", "cancelled"}}.dump();
    json j;
    j["ok"] = !timedOut && code == 0;
    j["exit_code"] = (int)code;
    j["output"] = trunc(ansiToUtf8(out), 30000);
    if (timedOut) j["note"] = "超时" + std::to_string(timeoutS) + "s已终止";
    return j.dump();
}

std::string execTool(const std::string& name, const std::string& argsStr) {
    json args = json::parse(argsStr, nullptr, false);
    if (args.is_discarded() || !args.is_object()) args = json::object();

    if (name == "fcc_rpc") {
        std::string domain = args.value("domain", "");
        std::string op = args.value("op", "");
        if (domain.empty() || op.empty())
            return json{{"error", "fcc_rpc: need domain + op"}}.dump();
        json callArgs = json::object();
        if (args.contains("args") && args["args"].is_object())
            callArgs = args["args"];
        else if (args.contains("args") && args["args"].is_string()) {
            // 容错: 模型把args给成JSON字符串
            json a2 = json::parse(args["args"].get<std::string>(), nullptr, false);
            if (!a2.is_discarded() && a2.is_object()) callArgs = std::move(a2);
        }
        const char* r = fccRpcDispatch(domain.c_str(), op.c_str(),
                                       callArgs.dump().c_str());
        std::string out = r ? r : "{}";
        if (domain == "editor" && op == "new_canvas" &&
            out.find("\"ok\"") != std::string::npos)
            out += waitEditorCanvasReady();   // {...}{...} 两段拼接(可解析性足够)
        return out;
    }
    if (name == "screenshot") return toolScreenshot(args);
    if (name == "screenshot_frames") return toolScreenshotFrames(args);
    if (name == "lua") return toolLua(args);
    if (name == "read" || name == "write" || name == "grep") {
        if (!g_config.llmToolFile)
            return json{{"error", name + " disabled (config llm.tool_file=false)"}}.dump();
        if (name == "read") return toolRead(args);
        if (name == "write") return toolWrite(args);
        return toolGrep(args);
    }
    if (name == "web_search") {
        if (!g_config.llmToolWeb)
            return json{{"error", "web_search disabled (config llm.tool_web=false)"}}.dump();
        return toolWebSearch(args);
    }
    if (name == "download") {
        if (!g_config.llmToolWeb)
            return json{{"error", "download disabled (config llm.tool_web=false)"}}.dump();
        return toolDownload(args);
    }
    if (name == "cmd") {
        if (!g_config.llmToolCmd)
            return json{{"error", "cmd disabled (config llm.tool_cmd=false)"}}.dump();
        return toolCmd(args);
    }
    return json{{"error", "unknown tool: " + name}}.dump();
}

// ── agent 主循环(worker线程) ────────────────────────────────────────────────
void runAgentLoop(const std::string& prompt) {
    auto& S = g_s;
    S.step = 0;
    S.cancel = false;
    S.state = (int)St::Running;
    S.t0 = std::chrono::steady_clock::now();
    S.elapsedMs = 0;
    {
        std::lock_guard<std::mutex> lk(S.mtx);
        S.streamingText.clear();
        S.streamingReasoning.clear();
        S.lastError.clear();
        Msg u;
        u.role = "user";
        u.text = prompt;
        S.history.push_back(std::move(u));
    }
    pushEvent("user", prompt);
    LOGI("[llm] chat start: %s", trunc(prompt, 200).c_str());

    int maxSteps = g_config.llmMaxSteps;
    if (maxSteps < 1) maxSteps = 1;

    while (true) {
        if (S.cancel.load()) { S.state = (int)St::Cancelled; break; }
        if (S.step.load() >= maxSteps) {
            pushEvent("status", "已达最大步数 " + std::to_string(maxSteps) + ",停止");
            S.state = (int)St::Done;
            break;
        }
        // 请求参数(g_config快照)
        ChatParams p;
        p.apiUrl = g_config.llmApiUrl;
        p.apiKey = g_config.llmApiKey;
        p.model = g_config.llmModel;
        p.reasoning = g_config.llmReasoning;
        p.temperature = g_config.llmTemperature >= 0 ? g_config.llmTemperature : -1.f;
        p.maxTokens = g_config.llmMaxTokens;
        p.stream = true;
        p.tools = toolDefs(g_config.llmVision);

        auto msgs = buildRequestMessages();
        StreamCallbacks cb;
        cb.onContent = [](const std::string& t) {
            std::lock_guard<std::mutex> lk(g_s.mtx);
            g_s.streamingText += t;
        };
        cb.onReasoning = [](const std::string& t) {
            std::lock_guard<std::mutex> lk(g_s.mtx);
            g_s.streamingReasoning += t;
        };
        ChatResult r = chatCompletion(p, msgs, cb, &S.cancel);
        {
            std::lock_guard<std::mutex> lk(S.mtx);
            S.streamingText.clear();
            S.streamingReasoning.clear();
        }
        if (!r.ok) {
            if (S.cancel.load()) { S.state = (int)St::Cancelled; break; }
            S.state = (int)St::Error;
            S.lastError = r.error;
            pushEvent("error", "请求失败: " + r.error);
            LOGW("[llm] chat error: %s", trunc(r.error, 300).c_str());
            break;
        }
        // assistant消息入历史(含tool_calls)
        Msg a;
        a.role = "assistant";
        a.text = r.content;
        if (!r.toolCalls.empty()) {
            json tcs = json::array();
            for (const auto& tc : r.toolCalls)
                tcs.push_back({{"id", tc.id},
                               {"type", "function"},
                               {"function", {{"name", tc.name},
                                             {"arguments", tc.arguments}}}});
            a.extra["tool_calls"] = std::move(tcs);
        }
        {
            std::lock_guard<std::mutex> lk(S.mtx);
            S.history.push_back(std::move(a));
        }
        if (r.toolCalls.empty()) {
            if (!r.content.empty()) pushEvent("assistant", r.content);
            S.state = (int)St::Done;
            LOGI("[llm] chat done: %s", trunc(r.content, 200).c_str());
            break;
        }
        // 执行工具链
        for (const auto& tc : r.toolCalls) {
            if (S.cancel.load()) break;
            {
                std::lock_guard<std::mutex> lk(S.mtx);
                S.lastTool = tc.name;
            }
            std::string callDesc = tc.name + " " + tc.arguments;
            pushEvent("tool_call", trunc(callDesc, 800));
            std::string result = execTool(tc.name, tc.arguments);
            pushEvent("tool_result", result);
            Msg t;
            t.role = "tool";
            t.text = trunc(result, kToolResultMax);
            t.extra["tool_call_id"] = tc.id;
            {
                std::lock_guard<std::mutex> lk(S.mtx);
                S.history.push_back(std::move(t));
            }
        }
        S.step++;
        if (S.cancel.load()) { S.state = (int)St::Cancelled; break; }
    }
    S.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - S.t0)
                      .count();
    if (S.state == (int)St::Cancelled)
        pushEvent("status", "已取消");
}

// ── 常驻 worker: 等待指令 → 执行一轮 ───────────────────────────────────────
void agentWorkerMain() {
    while (true) {
        std::string prompt;
        {
            std::unique_lock<std::mutex> lk(g_s.cvMtx);
            g_s.cv.wait(lk, [] { return g_s.startPending || g_s.shutdownFlag; });
            if (g_s.shutdownFlag && !g_s.startPending) return;
            prompt = g_s.pendingPrompt;
            g_s.pendingPrompt.clear();
            g_s.startPending = false;
        }
        runAgentLoop(prompt);
    }
}

void ensureWorker() {
    // worker 常驻; startPending 保证不会并发进入 runAgentLoop
    static std::once_flag s_once;
    std::call_once(s_once, [] { g_s.worker = std::thread(agentWorkerMain); });
}

} // namespace

// ── 公开API ─────────────────────────────────────────────────────────────────

bool startChat(const std::string& prompt) {
    if (prompt.empty()) return false;
    // 运行中: 不打断当前步骤 — 上下文追加user消息(同screenshot附图模式,
    // 下一步LLM请求buildMsgs自动携带, AI在下一轮工具迭代即见新指令)
    if (g_s.state.load() == (int)St::Running) {
        pushEvent("user", prompt);
        std::lock_guard<std::mutex> lk(g_s.mtx);
        Msg m;
        m.role = "user";
        m.text = prompt;
        g_s.history.push_back(std::move(m));
        return true;
    }
    ensureWorker();
    {
        std::lock_guard<std::mutex> lk(g_s.cvMtx);
        g_s.pendingPrompt = prompt;
        g_s.startPending = true;
    }
    g_s.cv.notify_one();
    return true;
}

void stopChat() { g_s.cancel = true; }

void clearSession() {
    if (g_s.state.load() == (int)St::Running) {
        g_s.cancel = true;
        // 等 worker 离开 Running(网络中止通常<1s; 兜底3s)
        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(3);
        while (g_s.state.load() == (int)St::Running &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::lock_guard<std::mutex> lk(g_s.mtx);
    g_s.history.clear();
    g_s.events.clear();
    g_s.droppedEvents = 0;
    g_s.streamingText.clear();
    g_s.streamingReasoning.clear();
    g_s.lastTool.clear();
    g_s.lastError.clear();
    g_s.step = 0;
    g_s.elapsedMs = 0;
    g_s.state = (int)St::Idle;
}

nlohmann::json getStatus() {
    auto& S = g_s;
    json j;
    j["state"] = stName((St)S.state.load());
    j["step"] = S.step.load();
    j["max_steps"] = g_config.llmMaxSteps;
    j["elapsed_ms"] = S.elapsedMs.load();
    {
        std::lock_guard<std::mutex> lk(S.mtx);
        j["event_total"] = S.droppedEvents + (int)S.events.size();
        j["last_tool"] = S.lastTool;
        j["streaming"] = !S.streamingText.empty() || !S.streamingReasoning.empty();
        j["streaming_len"] = S.streamingText.size() + S.streamingReasoning.size();
        j["last_error"] = S.lastError;
        j["history_len"] = S.history.size();
    }
    j["model"] = g_config.llmModel;
    j["work_dir"] = workDir();                    // 实际生效(空=图片目录且无图)
    j["work_dir_configured"] = !g_config.llmWorkDir.empty();
    return j;
}

nlohmann::json getEvents(int fromIdx) {
    json j;
    std::lock_guard<std::mutex> lk(g_s.mtx);
    int total = g_s.droppedEvents + (int)g_s.events.size();
    j["total"] = total;
    json arr = json::array();
    if (fromIdx < g_s.droppedEvents) fromIdx = g_s.droppedEvents;
    for (int i = fromIdx; i < total; i++) {
        const AgentEvent& e = g_s.events[(size_t)(i - g_s.droppedEvents)];
        arr.push_back({{"i", e.index}, {"time", e.time},
                       {"type", e.type}, {"text", e.text},
                       {"has_image", !e.imageB64Png.empty()}});
    }
    j["events"] = std::move(arr);
    return j;
}

std::vector<AgentEvent> eventsSnapshot(int fromIdx, int* total) {
    std::vector<AgentEvent> out;
    {
        std::lock_guard<std::mutex> lk(g_s.mtx);
        if (total) *total = g_s.droppedEvents + (int)g_s.events.size();
        if (fromIdx < g_s.droppedEvents) fromIdx = g_s.droppedEvents;
        int tot = g_s.droppedEvents + (int)g_s.events.size();
        for (int i = fromIdx; i < tot; i++)
            out.push_back(g_s.events[(size_t)(i - g_s.droppedEvents)]);
    }
    return out;
}

std::string streamingSnapshot() {
    std::lock_guard<std::mutex> lk(g_s.mtx);
    if (g_s.streamingReasoning.empty() && g_s.streamingText.empty())
        return {};
    if (g_s.streamingText.empty()) return g_s.streamingReasoning;
    if (g_s.streamingReasoning.empty()) return g_s.streamingText;
    return g_s.streamingReasoning + "\n──\n" + g_s.streamingText;
}

nlohmann::json getHistory() {
    json arr = json::array();
    std::lock_guard<std::mutex> lk(g_s.mtx);
    for (const auto& m : g_s.history) {
        json j;
        j["role"] = m.role;
        j["text"] = trunc(m.text, 4000);
        j["has_image"] = !m.imageB64Png.empty();
        if (m.extra.contains("tool_calls"))
            j["tool_calls"] = m.extra["tool_calls"];
        if (m.extra.contains("tool_call_id"))
            j["tool_call_id"] = m.extra["tool_call_id"];
        arr.push_back(std::move(j));
    }
    return json{{"count", arr.size()}, {"messages", std::move(arr)}};
}

nlohmann::json configJson() {
    json j;
    j["url"] = g_config.llmApiUrl;
    j["model"] = g_config.llmModel;
    // api_key 掩码输出(仅末4位) — 防 RPC 回显泄漏完整 key
    {
        const std::string& k = g_config.llmApiKey;
        j["api_key"] = k.size() > 4 ? "****" + k.substr(k.size() - 4) : k;
    }
    j["vision"] = g_config.llmVision;
    j["reasoning"] = g_config.llmReasoning;
    j["temperature"] = g_config.llmTemperature;
    j["max_steps"] = g_config.llmMaxSteps;
    j["max_tokens"] = g_config.llmMaxTokens;
    j["work_dir"] = g_config.llmWorkDir;
    j["tool_file"] = g_config.llmToolFile;
    j["tool_web"] = g_config.llmToolWeb;
    j["tool_cmd"] = g_config.llmToolCmd;
    j["local"] = isLocalUrl(g_config.llmApiUrl);
    return j;
}

bool applyConfig(const nlohmann::json& cfg) {
    if (!cfg.is_object()) return false;
    bool changed = false;
    auto setStr = [&](std::initializer_list<const char*> keys, std::string& dst) {
        for (const char* k : keys) {
            if (cfg.contains(k) && cfg[k].is_string() &&
                !cfg[k].get<std::string>().empty()) {
                dst = cfg[k].get<std::string>();
                changed = true;
                return;
            }
        }
    };
    auto setBool = [&](const char* k, bool& dst) {
        if (cfg.contains(k) && cfg[k].is_boolean()) {
            dst = cfg[k].get<bool>();
            changed = true;
        }
    };
    setStr({"api_url", "url"}, g_config.llmApiUrl);
    setStr({"model"}, g_config.llmModel);
    // #9656: api_key超长防御 — 巨key(实测329MB)曾致fcc.json膨胀, 每次设置
    // 保存需序列化329MB=21s冻结(信息栏切换vsync/fps"严重卡顿"根因)。
    // 正常key<200字符, 上限4KB; 超长拒绝+警告
    for (const char* k : {"api_key", "key"}) {
        if (cfg.contains(k) && cfg[k].is_string()) {
            std::string v = cfg[k].get<std::string>();
            if (v.empty()) break;
            if (v.size() > 4096) {
                dbgPrint("[llm] api_key超长(%zu字节)已拒绝(防fcc.json膨胀冻结)\n",
                         v.size());
                break;
            }
            g_config.llmApiKey = v;
            changed = true;
            break;
        }
    }
    setBool("vision", g_config.llmVision);
    setBool("reasoning", g_config.llmReasoning);
    if (cfg.contains("temperature") && cfg["temperature"].is_number()) {
        float t = cfg["temperature"].get<float>();
        if (t >= 0 && t <= 2) { g_config.llmTemperature = t; changed = true; }
    }
    if (cfg.contains("max_steps") && cfg["max_steps"].is_number()) {
        int v = cfg["max_steps"].get<int>();
        g_config.llmMaxSteps = v < 1 ? 1 : (v > 99999999 ? 99999999 : v);
        changed = true;
    }
    if (cfg.contains("max_tokens") && cfg["max_tokens"].is_number()) {
        int v = cfg["max_tokens"].get<int>();
        g_config.llmMaxTokens = v < 256 ? 256 : (v > 65536 ? 65536 : v);
        changed = true;
    }
    if (cfg.contains("work_dir") && cfg["work_dir"].is_string()) {
        std::string v = cfg["work_dir"].get<std::string>();
        if (g_config.llmWorkDir != v) {
            g_config.llmWorkDir = v;
            changed = true;
        }
    }
    setBool("tool_file", g_config.llmToolFile);
    setBool("tool_web", g_config.llmToolWeb);
    setBool("tool_cmd", g_config.llmToolCmd);
    if (changed) settingsSave();
    return changed;
}

void shutdown() {
    {
        std::lock_guard<std::mutex> lk(g_s.cvMtx);
        g_s.shutdownFlag = true;
        g_s.startPending = false;
    }
    g_s.cancel = true;
    g_s.cv.notify_all();
    // worker 内部 fcc_rpc 走 mainThreadSync(带超时), join 不会真死锁
    if (g_s.worker.joinable()) g_s.worker.join();
}

nlohmann::json toolDefsPub(bool vision) { return toolDefs(vision); }

} // namespace llm

// ── llm RPC域 ───────────────────────────────────────────────────────────────
namespace fccrpc {

bool rpcLlm(const char* op, const nlohmann::json& args, nlohmann::json& out) {
    using llm::startChat;
    if (!strcmp(op, "chat")) {
        std::string prompt = args.value("prompt", "");
        if (prompt.empty()) {
            out["error"] = "llm.chat: need prompt";
        } else {
            bool queued = startChat(prompt);
            out["ok"] = queued;
            out["note"] = "async; poll llm.status / llm.events";
        }
        return true;
    }
    if (!strcmp(op, "status")) { out = llm::getStatus(); return true; }
    if (!strcmp(op, "events")) {
        out = llm::getEvents(args.value("from", 0));
        return true;
    }
    if (!strcmp(op, "history")) { out = llm::getHistory(); return true; }
    if (!strcmp(op, "stop")) {
        llm::stopChat();
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "clear")) {
        llm::clearSession();
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "config")) {
        if (args.empty()) { out = llm::configJson(); return true; }
        out["changed"] = llm::applyConfig(args);
        out["config"] = llm::configJson();
        return true;
    }
    if (!strcmp(op, "tools")) {
        out["tools"] = llm::toolDefsPub(g_config.llmVision);
        return true;
    }
    out["error"] = std::string("llm: unknown op '") + op + "'";
    return true;
}

} // namespace fccrpc
