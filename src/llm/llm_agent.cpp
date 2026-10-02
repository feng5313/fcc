// ============================================================================
// llm_agent.cpp — AI助手 Agent 实现(工具循环)
//
// 核心循环: 系统提示词+会话历史 → chatCompletion(流式) →
//   有 tool_calls → 执行工具 → role:tool 消息回填 → 循环(≤max_steps)；
//   纯文本 → 终答(Done)。
// 工具: fcc_rpc(软件全部RPC域) / screenshot(截图附下一条合成user消息) /
//       lua(脚本执行)。
//
// 线程: 常驻 worker(条件变量驱动)。网络IO/工具执行均在 worker 线程;
// mutex 只保护短临界区(历史追加/事件/流式文本)。主线程永不 join worker
// (除 shutdown 退出路径) — startChat 仅 cancel+入队+notify。
// ============================================================================
#include "llm_agent.h"
#include "llm_client.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <mutex>
#include <thread>

#include "../config.h"
#include "../debug_server.h"
#include "../fcc_rpc.h"
#include "../log.h"
#include "../plugins/plugin_host.h"
#include "../settings_ui.h"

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
    auto now = system_clock::now();
    auto t = system_clock::to_time_t(now);
    int ms = (int)(duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000);
    struct tm lt;
    localtime_s(&lt, &t);
    char buf[40];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d", lt.tm_hour, lt.tm_min,
             lt.tm_sec, ms);
    return buf;
}

std::string trunc(const std::string& s, size_t maxLen) {
    if (s.size() <= maxLen) return s;
    return s.substr(0, maxLen) + "…(截断)";
}

void pushEvent(const char* type, const std::string& text) {
    std::lock_guard<std::mutex> lk(g_s.mtx);
    AgentEvent e;
    e.index = g_s.droppedEvents + (int)g_s.events.size();
    e.time = nowTimeStr();
    e.type = type;
    e.text = trunc(text, kEventTextMax);
    g_s.events.push_back(std::move(e));
    if (g_s.events.size() > (size_t)kMaxEvents) {
        size_t drop = g_s.events.size() - kMaxEvents;
        g_s.events.erase(g_s.events.begin(), g_s.events.begin() + drop);
        g_s.droppedEvents += (int)drop;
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
        s += "3. screenshot(max_dim): 截取当前软件界面查看效果(图片自动附到消息里)。\n";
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
        params["properties"] = std::move(props);
        json fn;
        fn["name"] = "screenshot";
        fn["description"] = "截取当前软件界面给模型查看(查看绘图效果/界面状态)";
        fn["parameters"] = std::move(params);
        tools.push_back({{"type", "function"}, {"function", std::move(fn)}});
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
    std::string b64, err;
    int w = 0, h = 0;
    if (!debugServerCapturePngBase64(maxDim, b64, &w, &h, err))
        return json{{"error", "screenshot failed: " + err}}.dump();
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
    if (name == "lua") return toolLua(args);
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
    if (maxSteps > 64) maxSteps = 64;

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
    ensureWorker();
    // 运行中: 中止当前轮, worker 收尾后自动接新指令
    if (g_s.state.load() == (int)St::Running) g_s.cancel = true;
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
                       {"type", e.type}, {"text", e.text}});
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
    j["api_key"] = g_config.llmApiKey;
    j["vision"] = g_config.llmVision;
    j["reasoning"] = g_config.llmReasoning;
    j["temperature"] = g_config.llmTemperature;
    j["max_steps"] = g_config.llmMaxSteps;
    j["max_tokens"] = g_config.llmMaxTokens;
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
    setStr({"api_key", "key"}, g_config.llmApiKey);
    setBool("vision", g_config.llmVision);
    setBool("reasoning", g_config.llmReasoning);
    if (cfg.contains("temperature") && cfg["temperature"].is_number()) {
        float t = cfg["temperature"].get<float>();
        if (t >= 0 && t <= 2) { g_config.llmTemperature = t; changed = true; }
    }
    if (cfg.contains("max_steps") && cfg["max_steps"].is_number()) {
        int v = cfg["max_steps"].get<int>();
        g_config.llmMaxSteps = v < 1 ? 1 : (v > 64 ? 64 : v);
        changed = true;
    }
    if (cfg.contains("max_tokens") && cfg["max_tokens"].is_number()) {
        int v = cfg["max_tokens"].get<int>();
        g_config.llmMaxTokens = v < 256 ? 256 : (v > 65536 ? 65536 : v);
        changed = true;
    }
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
