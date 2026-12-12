// ============================================================================
// js_plugin.cpp — fcc_js_plugin.dll: QuickJS JavaScript 桥插件 (#3363)
//
// 双导出:
//   fcc_plugin_get_api() — 标准 FccPluginApi (宿主扫描线程异步加载)
//   fcc_js_get_api()     — FccJsApi (主体 js_facade 懒加载转发)
//
// 线程模型: QuickJS runtime/全部 context 仅 worker 线程独占(仿 lua_plugin
// worker 语义)。执行类接口(setup/tick/eval/destroy)任意线程入队异步执行;
// poll_change/context_count 同步查询(变更队列独立锁, 不触 JS)。
// runtime 在宿主扫描线程创建 → 栈顶快照属创建线程, worker 每次执行 JS 前
// 必须调 JS_UpdateStackTop 对齐本线程栈(否则 stack_limit 失真, 平凡代码也
// 报 "Maximum call stack size exceeded")。
//
// 脚本环境: 通用 JS 解释器 — DOM 最小面(document.getElementById/
// getAttribute/setAttribute)、requestAnimationFrame/setTimeout、console。
// 宿主经 setup_context 可选注入元素快照表, 每帧 tick 驱动到期回调,
// setAttribute 变更经 poll_change 排空回宿主消费; 任意代码经 eval 异步求值。
// ============================================================================
#include "fcc_js_api.h"
#include "../fcc_plugin_api.h"
#include <quickjs.h>
#include <nlohmann/json.hpp>   // RPC args 解析(header-only; include目录 3rd/json/single_include)

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>   // va_list (jsLog)
#include <cstdlib>   // _strdup / free (apiPollChange/apiFreeStr)
#include <cstdio>    // snprintf / vsnprintf
#include <cstring>
#include <eh.h>       // (#3363) _set_se_translator (worker SEH现场打印+降级)
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#include <windows.h>  // (#3363) GetModuleHandleExA (SEH现场模块定位)
#endif

namespace {

// ---------------------------------------------------------------------------
// 插件日志: 经 FccHostApi.log 走宿主统一日志通道(lua 插件同口径) —
// 插件内嵌 log.cpp 的 g_debugEnabled 是本 DLL 独立静态量, 宿主 --debug
// 开不到它, LOG* 全静默。
// ---------------------------------------------------------------------------
const FccHostApi* g_host = nullptr;   // 前置声明(下方生命周期节赋值)

static void jsLog(const char* fmt, ...) {
    if (!g_host || !g_host->log) return;
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, args);
    va_end(args);
    if (n > 0) g_host->log("%s", buf);
}

// ---------------------------------------------------------------------------
// 中断护栏: 失控脚本(死循环)超时中止, 防 worker 卡死拖垮插件卸载
// ---------------------------------------------------------------------------
static int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::atomic<int64_t> g_interruptDeadline{0};   // 0=关; >nowMs=中止JS执行

int jsInterruptHandler(JSContext*, void*) {
    int64_t d = g_interruptDeadline.load(std::memory_order_relaxed);
    return (d != 0 && nowMs() > d) ? 1 : 0;   // 非0 → JS_ThrowInterrupted
}

void armInterrupt(int seconds) {
    g_interruptDeadline.store(nowMs() + (int64_t)seconds * 1000,
                              std::memory_order_relaxed);
}
void disarmInterrupt() { g_interruptDeadline.store(0, std::memory_order_relaxed); }

// ---------------------------------------------------------------------------
// 变更队列(setAttribute → 宿主排空): worker push / 宿主线程 poll, 独立锁
// ---------------------------------------------------------------------------
struct Change { std::string id, attr, value; };
struct ChangeQueue {
    std::vector<Change> items;
    std::mutex mtx;
};

std::mutex g_cqMutex;   // 保护 g_changeQueues 映射本身
std::unordered_map<std::string, std::shared_ptr<ChangeQueue>> g_changeQueues;

// ---------------------------------------------------------------------------
// 上下文状态(worker 线程独占; 除 cq 共享指针)
// ---------------------------------------------------------------------------
struct JsTimer { JSValue fn; double deadline; };

struct JsContext {
    JSContext* ctx = nullptr;
    std::shared_ptr<ChangeQueue> cq;             // 变更队列(跨线程)
    std::string cqKey;                           // g_changeQueues 登记键(注销用)
    // DOM 元素快照: id → (attr → value) — worker 独占
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> elements;
    std::vector<JsTimer> timers;                 // rAF/setTimeout 待触发(JS值归ctx)
    double lastT = 0.0;                          // 最近 tick 文档时间(秒)
    // (#3363交互) 持久元素对象(id→JSValue, getElementById 返回同一身份 —
    // 监听器/属性绑定不因重复查询丢失) + 事件监听器表((id,type)→[fn], JS值
    // 归ctx) + document 级监听(type→[fn], 事件冒泡末端) + document对象引用。
    std::unordered_map<std::string, JSValue> elementObjs;
    // (#3363冒泡) e快照父链: id→父id(组父)。handleEvent 派发后沿链向上冒泡
    // (DOM标准: 组上监听器收到子元素点击), stopPropagation 中断。
    std::unordered_map<std::string, std::string> parentOf;
    // (#3380) textContent 存储(id→文本; 访问器getter返回/setter更新 — 动态SVG文字)。
    std::unordered_map<std::string, std::string> textContents;
    std::map<std::pair<std::string, std::string>, std::vector<JSValue>> listeners;
    std::map<std::string, std::vector<JSValue>> docListeners;
    JSValue docObj = JS_UNDEFINED;
};

JSRuntime* g_rt = nullptr;
std::unordered_map<std::string, JsContext*> g_contexts;    // worker 独占
std::unordered_map<JSContext*, JsContext*> g_ctxToState;   // worker 独占(C函数查找)

// ---------------------------------------------------------------------------
// 任务队列(任意线程入队 → worker 执行)
// ---------------------------------------------------------------------------
enum TaskKind { TK_SETUP, TK_DESTROY, TK_TICK, TK_EVAL, TK_EVENT };
struct Task {
    TaskKind kind = TK_SETUP;
    std::string contextId;
    std::string payload;    // setup: elementsJs | eval: code | event: targetId
    std::string payload2;   // setup: scripts | event: eventType
    double time = 0.0;      // tick: 文档时间(秒)
    double evX = 0.0, evY = 0.0;   // (#3363) event: SVG画布px坐标(clientX/Y)
    int button = 0;         // event: 鼠标键(0左/1中/2右)
    int detail = 1;         // event: 点击计数(单击1/双击2)
    int64_t taskId = 0;     // eval: 结果id
};

std::mutex g_taskMutex;
std::condition_variable g_taskCv;
std::queue<Task> g_tasks;
std::thread g_worker;
std::atomic<bool> g_running{false};
std::atomic<int64_t> g_nextTaskId{1};

void enqueue(Task t) {
    { std::lock_guard<std::mutex> lk(g_taskMutex); g_tasks.push(std::move(t)); }
    g_taskCv.notify_one();
}

// eval 结果: poll 收取 + RPC 桥 promise 等待
struct EvalResult { int64_t id; std::string text; };
std::mutex g_resMutex;
std::condition_variable g_resCv;
std::vector<EvalResult> g_results;
std::unordered_map<int64_t, std::shared_ptr<std::promise<std::string>>> g_waiters;

// ---------------------------------------------------------------------------
// JS 工具
// ---------------------------------------------------------------------------
std::string toStdString(JSContext* ctx, JSValueConst v) {
    const char* s = JS_ToCString(ctx, v);
    std::string r = s ? s : "";
    if (s) JS_FreeCString(ctx, s);
    return r;
}

JsContext* stateForCtx(JSContext* ctx) {
    auto it = g_ctxToState.find(ctx);
    return it == g_ctxToState.end() ? nullptr : it->second;
}

std::string exceptionText(JSContext* ctx) {
    JSValue exc = JS_GetException(ctx);
    std::string msg = toStdString(ctx, exc);
    JS_FreeValue(ctx, exc);
    return msg.empty() ? "unknown exception" : msg;
}

// 结果字符串化: 字符串原样; 对象/数组 JSON.stringify(循环引用等回落 toString)
std::string stringifyResult(JSContext* ctx, JSValueConst v) {
    if (JS_IsString(v)) return toStdString(ctx, v);
    std::string out;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue json = JS_GetPropertyStr(ctx, global, "JSON");
    JS_FreeValue(ctx, global);
    if (!JS_IsUndefined(json)) {
        JSValue stringify = JS_GetPropertyStr(ctx, json, "stringify");
        if (JS_IsFunction(ctx, stringify)) {
            JSValue r = JS_Call(ctx, stringify, JS_UNDEFINED, 1, &v);
            if (JS_IsException(r)) {
                JSValue e = JS_GetException(ctx);   // 清挂起异常
                JS_FreeValue(ctx, e);
            } else {
                out = toStdString(ctx, r);
                JS_FreeValue(ctx, r);
            }
        }
        JS_FreeValue(ctx, stringify);
    }
    JS_FreeValue(ctx, json);
    if (out.empty()) out = toStdString(ctx, v);
    return out;
}

// ---------------------------------------------------------------------------
// DOM shim: document.getElementById / element.getAttribute /
// element.setAttribute / requestAnimationFrame / setTimeout / console
// ---------------------------------------------------------------------------
// element.getId: this.id 读取(JS_GetPropertyStr 新引用, 读毕释放)
static std::string thisId(JSContext* ctx, JSValueConst thisVal) {
    JSValue idv = JS_GetPropertyStr(ctx, thisVal, "id");
    std::string r = toStdString(ctx, idv);
    JS_FreeValue(ctx, idv);
    return r;
}

JSValue jsGetAttribute(JSContext* ctx, JSValueConst thisVal, int argc, JSValueConst* argv) {
    std::string id = thisId(ctx, thisVal);
    if (argc < 1) return JS_ThrowTypeError(ctx, "getAttribute: name required");
    std::string name = toStdString(ctx, argv[0]);
    JsContext* st = stateForCtx(ctx);
    if (st) {
        auto itE = st->elements.find(id);
        if (itE != st->elements.end()) {
            auto itA = itE->second.find(name);
            if (itA != itE->second.end())
                return JS_NewString(ctx, itA->second.c_str());
        }
    }
    return JS_NULL;   // 浏览器语义: 未设=null
}

JSValue jsSetAttribute(JSContext* ctx, JSValueConst thisVal, int argc, JSValueConst* argv) {
    std::string id = thisId(ctx, thisVal);
    std::string name = argc > 0 ? toStdString(ctx, argv[0]) : std::string();
    std::string value = argc > 1 ? toStdString(ctx, argv[1]) : std::string();
    JsContext* st = stateForCtx(ctx);
    if (st) {
        st->elements[id][name] = value;
        std::lock_guard<std::mutex> lk(st->cq->mtx);
        st->cq->items.push_back({id, name, value});
    }
    return JS_UNDEFINED;
}

// (#3363交互) 监听器注册/注销: 元素级(按 this.id)与 document 级(document 对象
// 无 id → 各自入口)。注销按函数对象身份(指针)匹配。JS值 Dup 入表(destroy 释放)。
JSValue jsAddEventListener(JSContext* ctx, JSValueConst thisVal, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "addEventListener: (type, listener) required");
    JsContext* st = stateForCtx(ctx);
    if (!st || !JS_IsFunction(ctx, argv[1])) return JS_UNDEFINED;
    std::string id = thisId(ctx, thisVal);
    std::string type = toStdString(ctx, argv[0]);
    st->listeners[{id, type}].push_back(JS_DupValue(ctx, argv[1]));
    return JS_UNDEFINED;
}

static bool sameFunction(JSContext* ctx, JSValueConst a, JSValueConst b) {
    if (!JS_IsFunction(ctx, a) || !JS_IsFunction(ctx, b)) return false;
    return JS_VALUE_GET_PTR(a) == JS_VALUE_GET_PTR(b);
}

JSValue jsRemoveEventListener(JSContext* ctx, JSValueConst thisVal, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "removeEventListener: (type, listener) required");
    JsContext* st = stateForCtx(ctx);
    if (!st) return JS_UNDEFINED;
    std::string id = thisId(ctx, thisVal);
    std::string type = toStdString(ctx, argv[0]);
    auto it = st->listeners.find({id, type});
    if (it == st->listeners.end()) return JS_UNDEFINED;
    for (size_t i = it->second.size(); i-- > 0; )
        if (sameFunction(ctx, it->second[i], argv[1])) {
            JS_FreeValue(ctx, it->second[i]);
            it->second.erase(it->second.begin() + (long)i);
        }
    if (it->second.empty()) st->listeners.erase(it);
    return JS_UNDEFINED;
}

JSValue jsDocAddEventListener(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "addEventListener: (type, listener) required");
    JsContext* st = stateForCtx(ctx);
    if (!st || !JS_IsFunction(ctx, argv[1])) return JS_UNDEFINED;
    std::string type = toStdString(ctx, argv[0]);
    st->docListeners[type].push_back(JS_DupValue(ctx, argv[1]));
    return JS_UNDEFINED;
}

JSValue jsDocRemoveEventListener(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "removeEventListener: (type, listener) required");
    JsContext* st = stateForCtx(ctx);
    if (!st) return JS_UNDEFINED;
    std::string type = toStdString(ctx, argv[0]);
    auto it = st->docListeners.find(type);
    if (it == st->docListeners.end()) return JS_UNDEFINED;
    for (size_t i = it->second.size(); i-- > 0; )
        if (sameFunction(ctx, it->second[i], argv[1])) {
            JS_FreeValue(ctx, it->second[i]);
            it->second.erase(it->second.begin() + (long)i);
        }
    if (it->second.empty()) st->docListeners.erase(it);
    return JS_UNDEFINED;
}

// (#3363交互) 事件对象控制面: stopPropagation 置标志(派发链检查),
// preventDefault no-op(宿主无默认行为可取消, DOM 兼容面补齐)
JSValue jsStopPropagation(JSContext* ctx, JSValueConst thisVal, int, JSValueConst*) {
    JS_SetPropertyStr(ctx, thisVal, "_stopped", JS_NewBool(ctx, 1));
    return JS_UNDEFINED;
}
JSValue jsPreventDefault(JSContext*, JSValueConst, int, JSValueConst*) {
    return JS_UNDEFINED;
}

// (#3380) textContent 访问器 — 动态SVG文字: el.textContent=值 捕获为变更回流宿主
// (svgJsDrive textContent分支→更新文字项+bakeTextItems重烘焙)。getter返回已存文本(未设=空)。
JSValue jsTextContentGetter(JSContext* ctx, JSValueConst thisVal, int, JSValueConst*) {
    std::string id = thisId(ctx, thisVal);
    JsContext* st = stateForCtx(ctx);
    if (st) {
        auto it = st->textContents.find(id);
        if (it != st->textContents.end()) return JS_NewString(ctx, it->second.c_str());
    }
    return JS_NewString(ctx, "");
}

JSValue jsTextContentSetter(JSContext* ctx, JSValueConst thisVal, int argc, JSValueConst* argv) {
    std::string id = thisId(ctx, thisVal);
    std::string value = (argc > 0) ? toStdString(ctx, argv[0]) : std::string();
    JsContext* st = stateForCtx(ctx);
    if (st) {
        st->textContents[id] = value;
        { std::lock_guard<std::mutex> lk(st->cq->mtx); st->cq->items.push_back({id, "textContent", value}); }
    }
    return JS_UNDEFINED;
}

// (#3363) style.display 访问器 — el.style.display='none'/'inline' → display
// 变更队列(DOM 常用语义面, 与 el.setAttribute('display',v) 同链, 宿主白名单
// display 轨消费); getter 经 elements 快照读(未设=null, 对齐 getAttribute 语义)。
JSValue jsStyleDisplayGetter(JSContext* ctx, JSValueConst thisVal, int, JSValueConst*) {
    std::string id = thisId(ctx, thisVal);
    JsContext* st = stateForCtx(ctx);
    if (st) {
        auto itE = st->elements.find(id);
        if (itE != st->elements.end()) {
            auto itA = itE->second.find("display");
            if (itA != itE->second.end()) return JS_NewString(ctx, itA->second.c_str());
        }
    }
    return JS_NULL;
}

JSValue jsStyleDisplaySetter(JSContext* ctx, JSValueConst thisVal, int argc, JSValueConst* argv) {
    std::string id = thisId(ctx, thisVal);
    std::string value = (argc > 0) ? toStdString(ctx, argv[0]) : std::string();
    JsContext* st = stateForCtx(ctx);
    if (st) {
        st->elements[id]["display"] = value;
        std::lock_guard<std::mutex> lk(st->cq->mtx);
        st->cq->items.push_back({id, "display", value});
    }
    return JS_UNDEFINED;
}

// 元素对象工厂: id + get/setAttribute + add/removeEventListener
// (DOM0 onclick 等属性为普通 JS 属性, 派发时读取 — 无需 C 钩子)
JSValue jsNewElementObj(JSContext* ctx, const std::string& id) {
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "id", JS_NewString(ctx, id.c_str()));
    JS_SetPropertyStr(ctx, obj, "getAttribute",
                      JS_NewCFunction(ctx, jsGetAttribute, "getAttribute", 1));
    JS_SetPropertyStr(ctx, obj, "setAttribute",
                      JS_NewCFunction(ctx, jsSetAttribute, "setAttribute", 2));
    JS_SetPropertyStr(ctx, obj, "addEventListener",
                      JS_NewCFunction(ctx, jsAddEventListener, "addEventListener", 2));
    JS_SetPropertyStr(ctx, obj, "removeEventListener",
                      JS_NewCFunction(ctx, jsRemoveEventListener, "removeEventListener", 2));
    // (#3380) textContent 访问器(el.textContent=值 → 变更队列; 动态SVG文字重烘焙)
    {
        JSAtom tcAtom = JS_NewAtom(ctx, "textContent");
        JSValue tcGet = JS_NewCFunction(ctx, jsTextContentGetter, "get textContent", 0);
        JSValue tcSet = JS_NewCFunction(ctx, jsTextContentSetter, "set textContent", 1);
        // JS_DefinePropertyGetSet内部已FreeValue getter/setter(所有权转移, quickjs.c:11787) —
        // 不可再FreeValue(双重释放→属性引用refcount提前归0→访问器失效setter不触发)。atom不被内部释放, 仍FreeAtom配平NewAtom。
        JS_DefinePropertyGetSet(ctx, obj, tcAtom, tcGet, tcSet, 0);
        JS_FreeAtom(ctx, tcAtom);
    }
    // (#3363) style.display 访问器(el.style.display='none' → display 变更队列;
    // styleObj 携带 id 供访问器 thisId 读取)
    {
        JSValue styleObj = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, styleObj, "id", JS_NewString(ctx, id.c_str()));
        JSAtom dAtom = JS_NewAtom(ctx, "display");
        JSValue dGet = JS_NewCFunction(ctx, jsStyleDisplayGetter, "get display", 0);
        JSValue dSet = JS_NewCFunction(ctx, jsStyleDisplaySetter, "set display", 1);
        JS_DefinePropertyGetSet(ctx, styleObj, dAtom, dGet, dSet, 0);
        JS_FreeAtom(ctx, dAtom);
        JS_SetPropertyStr(ctx, obj, "style", styleObj);
    }
    return obj;
}

// (#3363交互) 持久身份: 同 id 返回同一对象(监听器/属性绑定跨查询存活)
JSValue jsGetElementById(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    std::string id = argc > 0 ? toStdString(ctx, argv[0]) : std::string();
    JsContext* st = stateForCtx(ctx);
    if (st) {
        auto it = st->elementObjs.find(id);
        if (it != st->elementObjs.end()) return JS_DupValue(ctx, it->second);
        JSValue obj = jsNewElementObj(ctx, id);
        st->elementObjs[id] = JS_DupValue(ctx, obj);   // 槽持引用(destroy释放)
        return obj;
    }
    return jsNewElementObj(ctx, id);
}

JSValue jsRequestAnimationFrame(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    JsContext* st = stateForCtx(ctx);
    if (st && argc > 0 && JS_IsFunction(ctx, argv[0]))
        st->timers.push_back({JS_DupValue(ctx, argv[0]), st->lastT + 1.0 / 60.0});
    return JS_UNDEFINED;
}

JSValue jsSetTimeout(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    JsContext* st = stateForCtx(ctx);
    if (!st || argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_UNDEFINED;
    double ms = 0.0;
    JS_ToFloat64(ctx, &ms, argc > 1 ? argv[1] : JS_UNDEFINED);
    st->timers.push_back({JS_DupValue(ctx, argv[0]), st->lastT + ms / 1000.0});
    return JS_UNDEFINED;
}

JSValue jsConsoleLog(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    std::string line;
    for (int i = 0; i < argc; i++) {
        if (i) line += ' ';
        line += toStdString(ctx, argv[i]);
    }
    jsLog("[js] %s\n", line.c_str());
    return JS_UNDEFINED;
}

void buildShim(JSContext* ctx) {
    // 引用语义: JS_SetPropertyStr 消费(窃取)传入值; JS_GetGlobalObject 返回
    // 新引用(末尾释放); doc/console 交由 SetPropertyStr 接管, 手动 FreeValue
    // = 双重释放 → 堆损坏(引擎内崩溃) — 只释放自己持有的引用。
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue doc = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, doc, "getElementById",
                      JS_NewCFunction(ctx, jsGetElementById, "getElementById", 1));
    // (#3363交互) document 级监听(事件冒泡末端, addEventListener 同名语义)
    JS_SetPropertyStr(ctx, doc, "addEventListener",
                      JS_NewCFunction(ctx, jsDocAddEventListener, "addEventListener", 2));
    JS_SetPropertyStr(ctx, doc, "removeEventListener",
                      JS_NewCFunction(ctx, jsDocRemoveEventListener, "removeEventListener", 2));
    JS_SetPropertyStr(ctx, global, "document", doc);
    JS_SetPropertyStr(ctx, global, "requestAnimationFrame",
                      JS_NewCFunction(ctx, jsRequestAnimationFrame, "requestAnimationFrame", 1));
    JS_SetPropertyStr(ctx, global, "setTimeout",
                      JS_NewCFunction(ctx, jsSetTimeout, "setTimeout", 2));
    JSValue console = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, console, "log",
                      JS_NewCFunction(ctx, jsConsoleLog, "log", 1));
    JS_SetPropertyStr(ctx, console, "warn",
                      JS_NewCFunction(ctx, jsConsoleLog, "warn", 1));
    JS_SetPropertyStr(ctx, console, "error",
                      JS_NewCFunction(ctx, jsConsoleLog, "error", 1));
    JS_SetPropertyStr(ctx, global, "console", console);
    JS_SetPropertyStr(ctx, global, "window", JS_DupValue(ctx, global));
    JS_SetPropertyStr(ctx, global, "self", JS_DupValue(ctx, global));
    // (#3363交互) document 对象持久引用(事件冒泡 this=document 用; destroy释放)
    if (JsContext* st = stateForCtx(ctx)) {
        st->docObj = JS_GetPropertyStr(ctx, global, "document");
    }
    JS_FreeValue(ctx, global);
}

// ---------------------------------------------------------------------------
// 上下文生命周期(worker 线程)
// ---------------------------------------------------------------------------
void destroyContext(JsContext* st) {
    if (!st) return;
    JSContext* ctx = st->ctx;
    for (auto& tm : st->timers) JS_FreeValue(ctx, tm.fn);
    st->timers.clear();
    // (#3363交互) 持久元素对象/监听器表/document引用释放(值归ctx)
    for (auto& kv : st->elementObjs) JS_FreeValue(ctx, kv.second);
    st->elementObjs.clear();
    for (auto& kv : st->listeners)
        for (JSValue fn : kv.second) JS_FreeValue(ctx, fn);
    st->listeners.clear();
    for (auto& kv : st->docListeners)
        for (JSValue fn : kv.second) JS_FreeValue(ctx, fn);
    st->docListeners.clear();
    if (!JS_IsUndefined(st->docObj)) JS_FreeValue(ctx, st->docObj);
    st->docObj = JS_UNDEFINED;
    g_ctxToState.erase(ctx);
    JS_FreeContext(ctx);
    if (st->cq) {
        std::lock_guard<std::mutex> lk(g_cqMutex);
        g_changeQueues.erase(st->cqKey);
    }
    delete st;
}

void handleSetup(const Task& t) {
    auto it = g_contexts.find(t.contextId);
    if (it != g_contexts.end()) { destroyContext(it->second); g_contexts.erase(it); }
    JsContext* st = new JsContext();
    st->ctx = JS_NewContext(g_rt);
    if (!st->ctx) {
        jsLog("[js] JS_NewContext 失败: %s\n", t.contextId.c_str());
        delete st;
        return;
    }
    st->cq = std::make_shared<ChangeQueue>();
    st->cqKey = t.contextId;
    { std::lock_guard<std::mutex> lk(g_cqMutex); g_changeQueues[t.contextId] = st->cq; }
    g_contexts[t.contextId] = st;
    g_ctxToState[st->ctx] = st;
    buildShim(st->ctx);
    armInterrupt(10);
    // (#3363冒泡) e快照父链: [{id,tag,p,attrs}] → id→父id(组父)。
    // handleEvent 派发到命中元素后沿链向上(DOM冒泡语义)。
    {
        nlohmann::json jp = nlohmann::json::parse(t.payload, nullptr, false);
        if (!jp.is_discarded() && jp.is_array())
            for (const auto& el : jp)
                if (el.is_object() && el.contains("id")) {
                    std::string pid = el.value("p", std::string());
                    if (!pid.empty()) st->parentOf[el["id"].get<std::string>()] = pid;
                }
    }
    // DOM 快照: 宿主数组字面量 → bootstrap 填充(初始属性不入变更队列)
    std::string boot =
        "(function(){var els=" + t.payload + ";"
        "if(!els||!els.length)return;"
        "for(var i=0;i<els.length;i++){var e=document.getElementById(els[i].id);"
        "if(!e)continue;var a=els[i].attrs||{};"
        "for(var k in a)e.setAttribute(k,String(a[k]));}})();";
    JSValue r = JS_Eval(st->ctx, boot.c_str(), boot.size(), "<fcc-js-elements>", 0);
    if (JS_IsException(r))
        jsLog("[js] 元素快照初始化失败: %s\n", exceptionText(st->ctx).c_str());
    JS_FreeValue(st->ctx, r);
    // 载荷脚本(setup_context 的 scripts 参数, 按序执行)
    if (!t.payload2.empty()) {
        r = JS_Eval(st->ctx, t.payload2.c_str(), t.payload2.size(), "<fcc-js-script>", 0);
        if (JS_IsException(r))
            jsLog("[js] 脚本执行失败: %s\n", exceptionText(st->ctx).c_str());
        JS_FreeValue(st->ctx, r);
    }
    disarmInterrupt();
    { std::lock_guard<std::mutex> lk(st->cq->mtx); st->cq->items.clear(); }
    jsLog("[js] 上下文就绪: %s (elements=%zu scripts=%zuB)\n",
          t.contextId.c_str(), st->elements.size(), t.payload2.size());
}

void handleTick(const Task& t) {
    auto it = g_contexts.find(t.contextId);
    if (it == g_contexts.end()) return;
    JsContext* st = it->second;
    JSContext* ctx = st->ctx;
    // (#3363风主) 时钟倒退检测(动画面板进度条回跳seek): timer全部注册在未来
    // docTime域(rAF deadline=lastT+16.7ms), 宿主docTime倒退→全部永不到期→
    // 画面卡死直到docTime自然追回旧播放点。倒退帧平移全部deadline同差值,
    // 到期语义与连续播放一致(过期限timer当帧立即执行)。
    if (t.time < st->lastT - 1e-4) {
        const double back = st->lastT - t.time;
        for (auto& tm : st->timers) tm.deadline -= back;
    }
    st->lastT = t.time;
    // 到期回调移出(回调内可重注册新 timer, 不干扰本轮)
    std::vector<JsTimer> due;
    auto& timers = st->timers;
    for (size_t i = 0; i < timers.size();) {
        if (timers[i].deadline <= t.time) {
            due.push_back(timers[i]);
            timers.erase(timers.begin() + (long)i);
        } else i++;
    }
    if (due.empty()) return;
    armInterrupt(10);
    JSValue arg = JS_NewFloat64(ctx, t.time * 1000.0);   // 浏览器语义: 毫秒
    for (auto& tm : due) {
        JSValue r = JS_Call(ctx, tm.fn, JS_UNDEFINED, 1, &arg);
        if (JS_IsException(r))
            jsLog("[js] timer回调异常: %s\n", exceptionText(ctx).c_str());
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, arg);
    disarmInterrupt();
    for (auto& tm : due) JS_FreeValue(ctx, tm.fn);
}

// (#3363交互) 宿主命中测试后投递的 DOM 事件: 事件对象(浏览器语义面:
// type/target/currentTarget/clientX/clientY/x/y/button/detail + 控制面
// stopPropagation/preventDefault) → 三级派发:
//   ① DOM0 属性 on<type>(元素对象普通属性, 派发时读取)
//   ② 元素 addEventListener 监听(快照+Dup: 回调内可注销自身)
//   ③ document 级监听(冒泡末端) — stopPropagation 置 _stopped 后逐级中断
// 回调内 setAttribute → 变更队列 → 宿主 drainChanges → 渲染回流(下帧上屏)。
void handleEvent(const Task& t) {
    auto it = g_contexts.find(t.contextId);
    if (it == g_contexts.end()) return;
    JsContext* st = it->second;
    JSContext* ctx = st->ctx;
    JSValue elem;
    auto eo = st->elementObjs.find(t.payload);
    if (eo != st->elementObjs.end()) {
        elem = JS_DupValue(ctx, eo->second);
    } else {   // 事件先于脚本 getElementById: 持久建对象(后续查询同身份)
        elem = jsNewElementObj(ctx, t.payload);
        st->elementObjs[t.payload] = JS_DupValue(ctx, elem);
    }
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, t.payload2.c_str()));
    JS_SetPropertyStr(ctx, ev, "target", JS_DupValue(ctx, elem));
    JS_SetPropertyStr(ctx, ev, "currentTarget", JS_DupValue(ctx, elem));
    JS_SetPropertyStr(ctx, ev, "clientX", JS_NewFloat64(ctx, t.evX));
    JS_SetPropertyStr(ctx, ev, "clientY", JS_NewFloat64(ctx, t.evY));
    JS_SetPropertyStr(ctx, ev, "x", JS_NewFloat64(ctx, t.evX));
    JS_SetPropertyStr(ctx, ev, "y", JS_NewFloat64(ctx, t.evY));
    JS_SetPropertyStr(ctx, ev, "button", JS_NewInt32(ctx, t.button));
    JS_SetPropertyStr(ctx, ev, "detail", JS_NewInt32(ctx, t.detail));
    JS_SetPropertyStr(ctx, ev, "stopPropagation",
                      JS_NewCFunction(ctx, jsStopPropagation, "stopPropagation", 0));
    JS_SetPropertyStr(ctx, ev, "preventDefault",
                      JS_NewCFunction(ctx, jsPreventDefault, "preventDefault", 0));
    auto stopped = [&ctx, &ev]() {
        JSValue v = JS_GetPropertyStr(ctx, ev, "_stopped");
        bool s = JS_ToBool(ctx, v) > 0;
        JS_FreeValue(ctx, v);
        return s;
    };
    auto callFn = [&](JSValueConst fn, JSValueConst thisVal) {
        JSValue r = JS_Call(ctx, fn, thisVal, 1, &ev);
        if (JS_IsException(r))
            jsLog("[js] 事件回调异常: %s#%s: %s\n", t.payload.c_str(),
                  t.payload2.c_str(), exceptionText(ctx).c_str());
        JS_FreeValue(ctx, r);
    };
    armInterrupt(10);
    // (#3363冒泡) DOM事件冒泡: target→祖先链逐级派发(①DOM0属性②元素监听),
    // ev.currentTarget 逐级更新(DOM标准), stopPropagation 中断; 链顶后走
    // ③ document 级(冒泡末端, 原语义)。组上监听器因此收到子元素点击
    // (sr2按钮 <g id=bw1><rect id=wr1/> — bind 绑组, 命中子 rect)。
    {
        JSValue cur = JS_DupValue(ctx, elem);      // 当前级元素(引用自管)
        std::string curId = t.payload;
        for (int depth = 0; depth < 32; depth++) { // 32层防环
            JS_SetPropertyStr(ctx, ev, "currentTarget", JS_DupValue(ctx, cur));
            // ① DOM0 属性
            {
                std::string prop = "on" + t.payload2;
                JSValue h = JS_GetPropertyStr(ctx, cur, prop.c_str());
                if (JS_IsFunction(ctx, h)) callFn(h, cur);
                JS_FreeValue(ctx, h);
            }
            // ② 元素监听
            if (!stopped()) {
                auto lit = st->listeners.find({curId, t.payload2});
                if (lit != st->listeners.end() && !lit->second.empty()) {
                    std::vector<JSValue> fns = lit->second;
                    for (auto& fn : fns) JS_DupValue(ctx, fn);
                    for (JSValue fn : fns) {
                        if (!stopped()) callFn(fn, cur);
                        JS_FreeValue(ctx, fn);
                    }
                }
            }
            if (stopped()) { JS_FreeValue(ctx, cur); break; }
            // 下一级: 父链(组父)
            auto pit = st->parentOf.find(curId);
            if (pit == st->parentOf.end() || pit->second.empty()) {
                JS_FreeValue(ctx, cur);
                break;
            }
            curId = pit->second;
            JS_FreeValue(ctx, cur);
            auto eo2 = st->elementObjs.find(curId);
            if (eo2 != st->elementObjs.end()) {
                cur = JS_DupValue(ctx, eo2->second);
            } else {   // 父元素对象脚本未查询过: 持久建对象(同身份语义)
                cur = jsNewElementObj(ctx, curId);
                st->elementObjs[curId] = JS_DupValue(ctx, cur);
            }
        }
    }
    // ③ document 冒泡
    if (!stopped() && !JS_IsUndefined(st->docObj)) {
        auto dit = st->docListeners.find(t.payload2);
        if (dit != st->docListeners.end() && !dit->second.empty()) {
            std::vector<JSValue> fns = dit->second;
            for (auto& fn : fns) JS_DupValue(ctx, fn);
            for (JSValue fn : fns) {
                if (!stopped()) callFn(fn, st->docObj);
                JS_FreeValue(ctx, fn);
            }
        }
    }
    disarmInterrupt();
    JS_FreeValue(ctx, ev);
    JS_FreeValue(ctx, elem);
}

void handleEval(const Task& t) {
    std::string text;
    auto it = g_contexts.find(t.contextId);
    if (it == g_contexts.end()) {
        text = "ERR: context '" + t.contextId + "' not found";
    } else {
        JsContext* st = it->second;
        armInterrupt(10);
        JSValue r = JS_Eval(st->ctx, t.payload.c_str(), t.payload.size(),
                            "<fcc-js-eval>", 0);
        if (JS_IsException(r)) text = "ERR: " + exceptionText(st->ctx);
        else text = stringifyResult(st->ctx, r);
        JS_FreeValue(st->ctx, r);
        disarmInterrupt();
    }
    {
        std::lock_guard<std::mutex> lk(g_resMutex);
        g_results.push_back({t.taskId, std::move(text)});
        auto w = g_waiters.find(t.taskId);
        if (w != g_waiters.end()) {
            w->second->set_value(g_results.back().text);
            g_waiters.erase(w);
        }
    }
    g_resCv.notify_all();
}

void workerLoop() {
    // runtime 在宿主扫描线程创建 → 栈顶快照属于创建线程; worker 起点先对齐
    // 本线程栈(JS_UpdateStackTop), 此后每次处理任务前刷新(任务处理深度一致)。
    JS_UpdateStackTop(g_rt);
    // (#3363) worker线程SEH翻译器: 引擎深栈UAF时打印现场(模块+rva, 供反汇编)
    // 并经顶层catch优雅降级(销毁全部上下文, 不崩死进程; SVG JS静态显示)。
    _set_se_translator([](unsigned int code, _EXCEPTION_POINTERS* ep) {
        void* addr = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr;
        HMODULE m = nullptr; char mp[MAX_PATH] = "";
        if (addr) GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                     GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     (LPCSTR)addr, &m);
        const char* base = "unknown";
        unsigned long long rva = 0;
        if (m) {
            rva = (unsigned long long)((char*)addr - (char*)m);
            if (GetModuleFileNameA(m, mp, MAX_PATH) > 0) {
                base = mp; const char* s = mp + strlen(mp);
                while (s > mp && s[-1] != '\\' && s[-1] != '/') s--;
                base = s;
            }
        }
        jsLog("[js] worker SEH code=0x%08X at=%p mod=%s rva=%llX\n",
              code, addr, base, rva);
        throw std::runtime_error("js-worker-seh");
    });
    while (true) {
        Task t;
        {
            std::unique_lock<std::mutex> lk(g_taskMutex);
            g_taskCv.wait(lk, [] {
                return !g_tasks.empty() || !g_running.load(std::memory_order_relaxed);
            });
            if (g_tasks.empty()) break;   // 关停且队列空
            t = std::move(g_tasks.front());
            g_tasks.pop();
        }
        JS_UpdateStackTop(g_rt);   // 栈顶=本线程当前帧(与执行点一致)
        try {
            switch (t.kind) {
            case TK_SETUP: handleSetup(t); break;
            case TK_DESTROY: {
                auto it = g_contexts.find(t.contextId);
                if (it != g_contexts.end()) { destroyContext(it->second); g_contexts.erase(it); }
                break;
            }
            case TK_TICK: handleTick(t); break;
            case TK_EVAL: handleEval(t); break;
            case TK_EVENT: handleEvent(t); break;
            }
        } catch (const std::exception& e) {
            // 引擎/上下文状态可疑: 全量销毁防复崩(JS SVG静态降级, 新setup可重建)
            jsLog("[js] worker任务异常(上下文全量销毁): %s kind=%d\n",
                  e.what(), (int)t.kind);
            for (auto& kv : g_contexts) {
                auto q = kv.second->cqKey;
                destroyContext(kv.second);
                std::lock_guard<std::mutex> lk(g_cqMutex);
                g_changeQueues.erase(q);
            }
            g_contexts.clear();
        }
    }
}

// ---------------------------------------------------------------------------
// FccJsApi 实现(任意线程安全)
// ---------------------------------------------------------------------------
bool apiSetup(const char* id, const char* elementsJs, const char* scripts) {
    if (!g_running.load(std::memory_order_relaxed) || !id || !*id) return false;
    Task t;
    t.kind = TK_SETUP;
    t.contextId = id;
    t.payload = elementsJs ? elementsJs : "[]";
    t.payload2 = scripts ? scripts : "";
    enqueue(std::move(t));
    return true;
}

void apiDestroy(const char* id) {
    if (!g_running.load(std::memory_order_relaxed) || !id) return;
    Task t;
    t.kind = TK_DESTROY;
    t.contextId = id;
    enqueue(std::move(t));
}

void apiTick(const char* id, double tSec) {
    if (!g_running.load(std::memory_order_relaxed) || !id) return;
    Task t;
    t.kind = TK_TICK;
    t.contextId = id;
    t.time = tSec;
    enqueue(std::move(t));
}

bool apiDispatchEvent(const char* id, const char* targetId, const char* type,
                      double x, double y, int button, int detail) {
    if (!g_running.load(std::memory_order_relaxed) || !id || !targetId || !type)
        return false;
    Task t;
    t.kind = TK_EVENT;
    t.contextId = id;
    t.payload = targetId;
    t.payload2 = type;
    t.evX = x;
    t.evY = y;
    t.button = button;
    t.detail = detail;
    enqueue(std::move(t));
    return true;
}

int64_t apiEval(const char* id, const char* code) {
    if (!g_running.load(std::memory_order_relaxed) || !id || !code) return 0;
    Task t;
    t.kind = TK_EVAL;
    t.contextId = id;
    t.payload = code;
    t.taskId = g_nextTaskId.fetch_add(1);
    enqueue(std::move(t));
    return t.taskId;
}

int64_t apiPollResult(char* buf, int bufSize) {
    std::lock_guard<std::mutex> lk(g_resMutex);
    if (g_results.empty()) return 0;
    EvalResult r = std::move(g_results.front());
    g_results.erase(g_results.begin());
    if (buf && bufSize > 0) {
        snprintf(buf, (size_t)bufSize, "%s", r.text.c_str());
        if (bufSize > 0) buf[bufSize - 1] = '\0';
    }
    return r.id;
}

bool apiPollChange(const char* id, char** outId, char** outAttr, char** outValue) {
    if (!id) return false;
    std::shared_ptr<ChangeQueue> cq;
    {
        std::lock_guard<std::mutex> lk(g_cqMutex);
        auto it = g_changeQueues.find(id);
        if (it != g_changeQueues.end()) cq = it->second;
    }
    if (!cq) return false;
    std::lock_guard<std::mutex> lk(cq->mtx);
    if (cq->items.empty()) return false;
    const Change& c = cq->items.front();
    if (outId) *outId = _strdup(c.id.c_str());
    if (outAttr) *outAttr = _strdup(c.attr.c_str());
    if (outValue) *outValue = _strdup(c.value.c_str());
    cq->items.erase(cq->items.begin());
    return true;
}

void apiFreeStr(const char* s) { free((void*)s); }

int apiContextCount() {
    std::lock_guard<std::mutex> lk(g_cqMutex);
    return (int)g_changeQueues.size();
}

const char* apiRuntimeVersion() { return JS_GetVersion(); }

static const FccJsApi kJsApi = {
    FCC_JS_API_VERSION,
    apiSetup, apiDestroy, apiTick, apiDispatchEvent,
    apiPollChange, apiEval, apiPollResult,
    apiFreeStr, apiContextCount, apiRuntimeVersion,
    {},
};

// ---------------------------------------------------------------------------
// RPC 域 "js": eval / status (debug-server /rpc/js/<op> 与 plugin.rpc.call)
// ---------------------------------------------------------------------------
const char* rpcBridge(const char*, const char* op, const char* jsonArgs) {
    static thread_local std::string buf;
    buf.clear();
    if (!strcmp(op, "status")) {
        nlohmann::json out;
        out["ok"] = true;
        out["contexts"] = apiContextCount();
        out["quickjs"] = JS_GetVersion();
        buf = out.dump();
        return buf.c_str();
    }
    if (!strcmp(op, "eval")) {
        nlohmann::json a = nlohmann::json::parse(jsonArgs ? jsonArgs : "{}", nullptr, false);
        std::string code = a.is_object() && a.contains("code") && a["code"].is_string()
                               ? a["code"].get<std::string>() : "";
        std::string cid = a.is_object() && a.contains("contextId") && a["contextId"].is_string()
                              ? a["contextId"].get<std::string>() : "rpc";
        if (code.empty()) {
            buf = "{\"ok\":false,\"error\":\"eval: code required\"}";
            return buf.c_str();
        }
        // 上下文确保存在(setup 先于 eval 入队, FIFO 保序; 已存在=无操作)
        bool known = false;
        {
            std::lock_guard<std::mutex> lk(g_cqMutex);
            known = g_changeQueues.count(cid) != 0;
        }
        if (!known) apiSetup(cid.c_str(), "[]", "");
        int64_t id = apiEval(cid.c_str(), code.c_str());
        if (!id) {
            buf = "{\"ok\":false,\"error\":\"plugin not ready\"}";
            return buf.c_str();
        }
        auto prom = std::make_shared<std::promise<std::string>>();
        std::future<std::string> fut = prom->get_future();
        { std::lock_guard<std::mutex> lk(g_resMutex); g_waiters[id] = prom; }
        if (fut.wait_for(std::chrono::seconds(5)) == std::future_status::timeout) {
            std::lock_guard<std::mutex> lk(g_resMutex);
            g_waiters.erase(id);
            buf = "{\"ok\":false,\"error\":\"eval timeout (5s)\"}";
            return buf.c_str();
        }
        std::string text = fut.get();
        nlohmann::json out;
        if (text.rfind("ERR:", 0) == 0) {
            out["ok"] = false;
            out["error"] = text;
        } else {
            nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
            out["ok"] = true;
            out["result"] = parsed.is_discarded() ? nlohmann::json(text) : std::move(parsed);
        }
        buf = out.dump();
        return buf.c_str();
    }
    buf = "{\"ok\":false,\"error\":\"unknown op\"}";
    return buf.c_str();
}

// ---------------------------------------------------------------------------
// FccPluginApi 生命周期
// ---------------------------------------------------------------------------

bool pluginInit(const FccHostApi* host) {
    g_host = host;
    g_rt = JS_NewRuntime();
    if (!g_rt) {
        jsLog("[js] JS_NewRuntime 失败\n");
        return false;
    }
    JS_SetInterruptHandler(g_rt, jsInterruptHandler, nullptr);
    g_running.store(true);
    g_worker = std::thread(workerLoop);
    if (host && host->version >= 37 && host->rpc_register_domains) {
        host->rpc_register_domains("js", "js,eval,status", rpcBridge);
        jsLog("[js] QuickJS %s 就绪, RPC域 js 已注册\n", JS_GetVersion());
    } else {
        jsLog("[js] QuickJS %s 就绪\n", JS_GetVersion());
    }
    return true;
}

void pluginShutdown() {
    g_running.store(false);
    g_taskCv.notify_all();
    if (g_worker.joinable()) g_worker.join();
    if (g_host && g_host->version >= 37 && g_host->rpc_register_domains)
        g_host->rpc_register_domains("js", "", nullptr);   // 摘域
    { std::lock_guard<std::mutex> lk(g_resMutex); g_results.clear(); g_waiters.clear(); }
    { std::lock_guard<std::mutex> lk(g_cqMutex); g_changeQueues.clear(); }
    // worker 已停 → 上下文可安全释放
    for (auto& kv : g_contexts) destroyContext(kv.second);
    g_contexts.clear();
    g_ctxToState.clear();
    if (g_rt) { JS_FreeRuntime(g_rt); g_rt = nullptr; }
    jsLog("[js] 已关闭\n");
}

void pluginUpdate(double) {}

static const FccPluginApi kJsPluginApi = {
    FCC_PLUGIN_API_VERSION,
    FCC_CAT_SCRIPT,
    "js",
    "QuickJS embedded interpreter for fcc scripting",
    pluginInit, pluginShutdown, pluginUpdate,
    nullptr,        // funcs (category-specific: none)
    nullptr,        // handle_command
    {},             // reserved
};

} // namespace

// (#3363) 双导出入口:
// fcc_plugin_get_api — 标准插件入口(声明在 fcc_plugin_api.h 无导出宏;
// 定义不带 __declspec 防 C2375 链接不一致, linker pragma 显式导出, webm
// 插件同口径)。fcc_js_get_api — 声明(fcc_js_api.h)已带 FCC_JS_EXPORT,
// 定义继承不再重复宏。
extern "C" const FccPluginApi* fcc_plugin_get_api(void) {
    return &kJsPluginApi;
}
#pragma comment(linker, "/export:fcc_plugin_get_api")

extern "C" const FccJsApi* fcc_js_get_api(void) {
    return &kJsApi;
}