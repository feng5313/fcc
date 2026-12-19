// ============================================================================
// fcc Lua Plugin — Embeds LuaJIT and exposes fcc API to Lua scripts
//
// Features:
// 1. Embeds LuaJIT 2.1 interpreter
// 2. Creates 'fcc' Lua module wrapping all FccHostApi callbacks
// 3. Auto-loads scripts from <exe_dir>/lua/*.lua
// 4. Supports event callbacks: on_update(time), on_image_loaded(source, w, h)
// 5. HTTP functions: http_get, http_post (via WinINet)
// 6. Category: FCC_CAT_SCRIPT (scripting bridge; v37前复用python类别值)
//
// Build: Links against lua51.lib (LuaJIT static), no external DLL needed
// ============================================================================
#define _CRT_SECURE_NO_WARNINGS
#include "crt_safe.h"
#include "../file_io_util.h" // (#3307) 整文件读取统一 util
#include "fcc_plugin_api.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wininet.h>
#endif

#include <lua.hpp>
#include <luajit.h>

#include <string>
#include <vector>
#include "b64_util.h"   // #3301: l_base64_decode → b64::decode 统一实现
#include <filesystem>
#include <cstring>
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <fstream>
#include <thread>
#include <mutex>
#include <atomic>
#include <deque>
#include <tuple>
#include <condition_variable>
#include <chrono>   // timed_mutex try_lock_for(ms) 防互等死锁
#include <future>   // v34: 扩展RPC桥 promise/future
#include <unordered_map>
#include <set>

namespace fs = std::filesystem;

// fs::path ↔ UTF-8 string 转换：由 str_convert.h 提供
// (Windows MSVC: .string() returns ACP)
#include "str_convert.h"
using namespace fcc;

// P7 版本兼容：Lua 宿主 API 版本常量与 `-- fcc-api:` 声明解析（纯函数，
// 实现编入本 DLL：见 plugin_cmake.cmake LUA_PLUGIN_SOURCES）
#include "../compat.h"

// ============================================================================
// Global state
// ============================================================================
static const FccHostApi* g_host = nullptr;

// v54 (#3367): 真实FS文件IO白名单(宿主判定: 目录/json/lrc/fcc关联扩展,相对
// 资源寻址读放行；设置常规页"安全"勾选框放开为任意路径)。插件包fpk VFS为插件
// 私域不受限——各文件API保留VFS回退。宿主无此API时(同包构建理论不存在)保持旧行为。
static bool pluginIoAllowed(const char* path, bool write) {
    if (g_host && g_host->version >= 54 && g_host->io_allowed)
        return g_host->io_allowed(path, write);
    return true;
}

// v54 (#3367): io/os 库文件操作白名单包装 — io.open/io.lines/io.input/
// io.output/os.remove/os.rename 路径过白名单, 防止脚本绕过 fcc.read_file/
// write_file 直连标准库(luaL_openlibs 全开)。原函数存 registry, guard 转发。
static int ioGuardForward(lua_State* L, const char* regKey) {
    const int n = lua_gettop(L);
    lua_getfield(L, LUA_REGISTRYINDEX, regKey);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return 0; }
    lua_insert(L, 1);
    lua_call(L, n, LUA_MULTRET);
    return lua_gettop(L);
}
static int ioOpenGuarded(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    const char* mode = (lua_gettop(L) >= 2 && lua_isstring(L, 2)) ? lua_tostring(L, 2) : "r";
    const bool write = mode && (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+'));
    if (!pluginIoAllowed(path, write)) {
        lua_pushnil(L);
        lua_pushfstring(L, "io.open blocked by security policy: %s", path);
        return 2;
    }
    return ioGuardForward(L, "__fcc_io_open");
}
static int ioLinesGuarded(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    if (!pluginIoAllowed(path, false)) {
        lua_pushnil(L);
        lua_pushfstring(L, "io.lines blocked by security policy: %s", path);
        return 1;
    }
    return ioGuardForward(L, "__fcc_io_lines");
}
static int ioInputGuarded(lua_State* L) {
    if (lua_isstring(L, 1) && !pluginIoAllowed(lua_tostring(L, 1), false)) {
        lua_pushnil(L);
        lua_pushfstring(L, "io.input blocked by security policy: %s", lua_tostring(L, 1));
        return 2;
    }
    return ioGuardForward(L, "__fcc_io_input");
}
static int ioOutputGuarded(lua_State* L) {
    if (lua_isstring(L, 1) && !pluginIoAllowed(lua_tostring(L, 1), true)) {
        lua_pushnil(L);
        lua_pushfstring(L, "io.output blocked by security policy: %s", lua_tostring(L, 1));
        return 2;
    }
    return ioGuardForward(L, "__fcc_io_output");
}
static int osRemoveGuarded(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    if (!pluginIoAllowed(path, true)) {
        lua_pushnil(L);
        lua_pushfstring(L, "os.remove blocked by security policy: %s", path);
        return 2;
    }
    return ioGuardForward(L, "__fcc_os_remove");
}
static int osRenameGuarded(lua_State* L) {
    const char* from = luaL_checkstring(L, 1);
    const char* to = luaL_checkstring(L, 2);
    if (!pluginIoAllowed(from, true) || !pluginIoAllowed(to, true)) {
        lua_pushnil(L);
        lua_pushfstring(L, "os.rename blocked by security policy: %s -> %s", from, to);
        return 2;
    }
    return ioGuardForward(L, "__fcc_os_rename");
}
// 用 guard 替换 mod.fn; 原函数存 registry("__fcc_<mod>_<fn>")
static void ioGuardInstall(lua_State* L, const char* mod, const char* fn, lua_CFunction guard) {
    lua_getglobal(L, mod);
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }
    lua_getfield(L, -1, fn);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 2); return; }
    std::string key = std::string("__fcc_") + mod + "_" + fn;
    lua_setfield(L, LUA_REGISTRYINDEX, key.c_str());
    lua_pushcfunction(L, guard);
    lua_setfield(L, -2, fn);
    lua_pop(L, 1);
}
// luaL_openlibs 后调用: 安装全部 io/os 文件操作 guard
static void installIoOsGuards(lua_State* L) {
    ioGuardInstall(L, "io", "open", ioOpenGuarded);
    ioGuardInstall(L, "io", "lines", ioLinesGuarded);
    ioGuardInstall(L, "io", "input", ioInputGuarded);
    ioGuardInstall(L, "io", "output", ioOutputGuarded);
    ioGuardInstall(L, "os", "remove", osRemoveGuarded);
    ioGuardInstall(L, "os", "rename", osRenameGuarded);
}
static lua_State* g_L = nullptr;
static bool g_luaReady = false;

// Registered Lua callbacks (function references on the registry)
// 并行 src 向量记录注册者脚本路径(#2059): fcc.callbacks_drop(目录前缀) 按
// 来源卸载 — 扩展包删除时热重载流程据此清除幽灵回调(否则 on_update 永续)。
static std::vector<int> g_cbUpdates;
static std::vector<std::string> g_cbUpdateSrcs;
static std::vector<int> g_cbImageLoaded;
static std::vector<std::string> g_cbImageLoadedSrcs;
static std::vector<int> g_cbInputs;
static std::vector<std::string> g_cbInputSrcs;

// Thread for async event processing (legacy, replaced by g_workThread)

// Pending image events
static std::deque<std::tuple<std::string, int, int>> g_pendingImageEvents;
static std::mutex g_imageEventMutex;
static std::condition_variable g_imageEventCV;

// Callback mutex (protects g_cb* vectors)
static std::mutex g_callbackMutex;

static std::atomic<bool> g_shuttingDown{false};

// ============================================================================
// Async task queue + worker thread + result polling
// ARCHITECTURE (MANDATORY — do NOT bypass):
//   - Main thread: enqueues tasks via fcc_lua_exec(), polls results via fcc_lua_poll()
//   - Worker thread: owns the Lua state exclusively, executes tasks, stores results
//   - NO other thread may touch g_L. No locks needed around Lua state access.
// ============================================================================

struct LuaTask {
    std::string code;       // Lua code to execute
    uint64_t id = 0;        // Unique task ID
};

struct LuaResult {
    uint64_t id = 0;
    std::string output;     // Result string (from Lua return value or print)
    bool ok = false;
    std::string error;      // Error message if !ok
};

static std::deque<LuaTask> g_taskQueue;
static std::mutex g_taskQueueMutex;
static std::condition_variable g_taskQueueCV;

static std::deque<LuaResult> g_resultQueue;
static std::mutex g_resultQueueMutex;

// Render-thread UI callbacks (executed inside ImGui frame on main/render thread)
static std::vector<int> g_cbRenderUI;
static std::vector<std::string> g_cbRenderUISrcs;  // 注册者脚本路径(#2059)
// Protects Lua state during render-thread callbacks.
// recursive_timed_mutex — renderDrawCallback用try_lock_for限时获取(见其注释),
// 消除"worker持锁等主线程pump ↔ 主线程阻塞抢锁"互等死锁; 递归=worker任务
// 上下文(任务循环已持锁)内fcc.callbacks_drop可重入再取, 其renderUI段
// unref得以真正执行(旧timed_mutex同线程try_lock恒失败→泄漏, #2059加固)。
static std::recursive_timed_mutex g_luaRenderMutex;

static std::thread g_workThread;
static std::atomic<bool> g_workThreadRunning{false};
static std::atomic<uint64_t> g_nextTaskId{1};
// 忙碌标志(#2103): worker 正执行 exec 任务时置位, 供 fcc_lua_busy 查询
// (扩展加载在飞判定)。队列深度并入 fcc_lua_busy 返回值(入队未消费也计)。
static std::atomic<bool> g_luaExecuting{false};
// 启动脚本(lua/+scripts.txt+extensions/localDirs 的 loadAutoScripts)执行完
// 成标志 — gen-shader-cache 用它等全部扩展脚本跑完(其 set_inject 注入才会
// 被安装期编译), 任意脚本线程晚到不再漏掉。loadAutoScripts 在 worker 起点
// 锁内执行(不占任务队列), fcc_lua_busy 看不到它 → 需要独立信号。
static std::atomic<bool> g_bootScriptsDone{false};

// Pending update/image events for worker thread to process
static std::atomic<bool> g_needUpdateCallback{false};
static double g_pendingUpdateTime = 0.0;

// Keybind event queue: keybind C callbacks push action_id strings,
// worker thread drains them and dispatches to registered Lua handlers
static std::deque<std::string> g_keybindEvents;
static std::mutex g_keybindMutex;
// Map action_id → Lua registry ref (handler function)
static std::unordered_map<std::string, int> g_keybindHandlers;
static std::mutex g_keybindHandlerMutex;

// ============================================================================
// Deferred draw command queue — Lua enqueues on worker thread, render thread executes
// ============================================================================
struct DrawCmd {
    enum Type { TEXT, TEXT_SHADOWED, RECT } type;
    std::string font_family;
    float x, y, size;
    float r, g, b, a;        // main color
    float sr, sg, sb, sa;      // shadow color
    float radius;
    float w, h;               // rect dimensions
    std::string text;
};
static std::vector<DrawCmd> g_drawQueue;
static std::mutex g_drawQueueMutex;
static bool g_drawRegistered = false;  // whether we've registered the render callback

// ============================================================================
// Helper: log via host API
// ============================================================================
static inline void luaLog(const char* fmt, ...) {
    if (!g_host || !g_host->log) return;
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    g_host->log("%s", buf);
}

// ============================================================================
// JSON: minimal parser for Lua
// Provides a simple JSON encode/decode utility for Lua scripts
// ============================================================================

// Push a JSON value onto the Lua stack (recursive)
static void lua_push_json_value(lua_State* L, const char*& p, const char* end);

static void lua_skip_ws(const char*& p, const char* end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
}

static void lua_push_json_string(lua_State* L, const char*& p, const char* end) {
    // p points to opening '"'
    p++; // skip "
    std::string s;
    while (p < end && *p != '"') {
        if (*p == '\\' && p + 1 < end) {
            p++;
            switch (*p) {
                case '"': s += '"'; break;
                case '\\': s += '\\'; break;
                case '/': s += '/'; break;
                case 'n': s += '\n'; break;
                case 'r': s += '\r'; break;
                case 't': s += '\t'; break;
                case 'b': s += '\b'; break;
                case 'f': s += '\f'; break;
                case 'u': {
                    // Simple unicode escape: read 4 hex digits
                    if (p + 4 < end) {
                        char hex[5] = {p[1], p[2], p[3], p[4], 0};
                        unsigned cp = (unsigned)strtoul(hex, nullptr, 16);
                        p += 4;
                        // Encode as UTF-8
                        if (cp < 0x80) s += (char)cp;
                        else if (cp < 0x800) {
                            s += (char)(0xC0 | (cp >> 6));
                            s += (char)(0x80 | (cp & 0x3F));
                        } else {
                            s += (char)(0xE0 | (cp >> 12));
                            s += (char)(0x80 | ((cp >> 6) & 0x3F));
                            s += (char)(0x80 | (cp & 0x3F));
                        }
                    }
                    break;
                }
                default: s += *p; break;
            }
        } else {
            s += *p;
        }
        p++;
    }
    if (p < end) p++; // skip closing "
    lua_pushlstring(L, s.c_str(), s.size());
}

static void lua_push_json_value(lua_State* L, const char*& p, const char* end) {
    lua_skip_ws(p, end);
    if (p >= end) { lua_pushnil(L); return; }

    if (*p == '"') {
        lua_push_json_string(L, p, end);
    } else if (*p == '{') {
        p++; // skip {
        lua_newtable(L);
        lua_skip_ws(p, end);
        while (p < end && *p != '}') {
            lua_skip_ws(p, end);
            if (*p == '"') {
                lua_push_json_string(L, p, end); // key
                lua_skip_ws(p, end);
                if (p < end && *p == ':') p++;
                lua_push_json_value(L, p, end); // value
                lua_rawset(L, -3);
            }
            lua_skip_ws(p, end);
            if (p < end && *p == ',') p++;
            lua_skip_ws(p, end);
        }
        if (p < end) p++; // skip }
    } else if (*p == '[') {
        p++; // skip [
        lua_newtable(L);
        int idx = 1;
        lua_skip_ws(p, end);
        while (p < end && *p != ']') {
            lua_push_json_value(L, p, end);
            lua_rawseti(L, -2, idx++);
            lua_skip_ws(p, end);
            if (p < end && *p == ',') p++;
            lua_skip_ws(p, end);
        }
        if (p < end) p++; // skip ]
    } else if (strncmp(p, "true", 4) == 0) {
        lua_pushboolean(L, 1);
        p += 4;
    } else if (strncmp(p, "false", 5) == 0) {
        lua_pushboolean(L, 0);
        p += 5;
    } else if (strncmp(p, "null", 4) == 0) {
        lua_pushnil(L);
        p += 4;
    } else {
        // number
        char* numend;
        double d = strtod(p, &numend);
        if (numend == p) {
            lua_pushnil(L);
            p++;
        } else {
            // Push as integer if no decimal point
            if (d == (double)(long long)d && strchr(p, '.') == nullptr && strpbrk(p, "eE") == nullptr)
                lua_pushinteger(L, (lua_Integer)d);
            else
                lua_pushnumber(L, d);
            p = numend;
        }
    }
}

// json_decode(string) → Lua value
static int l_json_decode(lua_State* L) {
    size_t len;
    const char* str = luaL_checklstring(L, 1, &len);
    const char* p = str;
    const char* end = str + len;
    lua_push_json_value(L, p, end);
    return 1;
}

// Minimal JSON encode: encode Lua table to JSON string
static void json_encode_value(lua_State* L, int idx, std::string& out);

static void json_encode_string(const char* s, size_t len, std::string& out) {
    out += '"';
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += (char)c;
                }
        }
    }
    out += '"';
}

static void json_encode_value(lua_State* L, int idx, std::string& out) {
    int t = lua_type(L, idx);
    switch (t) {
        case LUA_TNIL: out += "null"; break;
        case LUA_TBOOLEAN: out += lua_toboolean(L, idx) ? "true" : "false"; break;
        case LUA_TNUMBER:
            {
                double d = lua_tonumber(L, idx);
                if (d == (double)(lua_Integer)d)
                    out += std::to_string((long long)d);
                else {
                    char buf[32];
                    snprintf(buf, sizeof(buf), "%.17g", d);
                    out += buf;
                }
            }
            break;
        case LUA_TSTRING: {
            size_t len; const char* s = lua_tolstring(L, idx, &len);
            json_encode_string(s, len, out);
            break;
        }
        case LUA_TTABLE: {
            // Check if array or object
            bool is_array = true;
            int n = 0;
            lua_pushnil(L);
            while (lua_next(L, idx)) {
                n++;
                if (lua_type(L, -2) != LUA_TNUMBER) { is_array = false; }
                lua_pop(L, 1);
            }
            if (is_array && n > 0) {
                out += '[';
                for (int i = 1; i <= n; i++) {
                    if (i > 1) out += ',';
                    lua_rawgeti(L, idx, i);
                    json_encode_value(L, lua_gettop(L), out);
                    lua_pop(L, 1);
                }
                out += ']';
            } else if (n == 0) {
                // Empty table — check if it's empty array or empty object
                lua_pushnil(L);
                if (lua_next(L, idx)) { lua_pop(L, 2); out += '{}'; }
                else out += "[]";
            } else {
                out += '{';
                bool first = true;
                lua_pushnil(L);
                while (lua_next(L, idx)) {
                    if (!first) out += ',';
                    first = false;
                    // key
                    int kt = lua_type(L, -2);
                    if (kt == LUA_TSTRING) {
                        size_t klen; const char* ks = lua_tolstring(L, -2, &klen);
                        json_encode_string(ks, klen, out);
                    } else if (kt == LUA_TNUMBER) {
                        out += '"';
                        double kd = lua_tonumber(L, -2);
                        if (kd == (double)(lua_Integer)kd)
                            out += std::to_string((long long)kd);
                        else {
                            char buf[32];
                            snprintf(buf, sizeof(buf), "%.17g", kd);
                            out += buf;
                        }
                        out += '"';
                    }
                    out += ':';
                    // After lua_next: key at -2, value at -1 (stack top).
                    // Encode the VALUE (stack top), NOT the key!
                    json_encode_value(L, lua_gettop(L), out);
                    lua_pop(L, 1);
                }
                out += '}';
            }
            break;
        }
        default:
            out += "null";
    }
}

// json_encode(value) → JSON string
static int l_json_encode(lua_State* L) {
    std::string out;
    json_encode_value(L, 1, out);
    lua_pushlstring(L, out.c_str(), out.size());
    return 1;
}

// ============================================================================
// HTTP functions using WinINet
// v30:
//   - wininetPerform(): shared core (sync & async paths, timeouts)
//   - Sync: l_http_get / l_http_post — unchanged semantics, run in caller thread
//   - Async: dedicated HTTP thread + coroutine yield/resume via fcc.async(),
//     so a multi-second download never stalls the render thread
//     (g_luaRenderMutex is released while the coroutine yields)
// ============================================================================

#ifdef _WIN32
#pragma comment(lib, "wininet.lib")

// Shared WinINet request core (thread-safe: no globals touched).
//   method: "GET"/"POST"; timeouts in ms (0 = WinINet defaults)
// Returns true + body on success; false + err on failure.
static bool wininetPerform(const std::string& method, const std::string& url,
                           const std::string& postData,
                           const std::vector<std::pair<std::string, std::string>>& headers,
                           DWORD timeoutMs, DWORD recvTimeoutMs,
                           std::string& body, std::string& err) {
    std::string surl(url);
    std::string scheme, host, path;
    size_t schemeEnd = surl.find("://");
    if (schemeEnd == std::string::npos) { err = "Invalid URL: no scheme"; return false; }
    scheme = surl.substr(0, schemeEnd);
    size_t hostStart = schemeEnd + 3;
    size_t pathStart = surl.find('/', hostStart);
    if (pathStart == std::string::npos) { host = surl.substr(hostStart); path = "/"; }
    else { host = surl.substr(hostStart, pathStart - hostStart); path = surl.substr(pathStart); }

    INTERNET_PORT port = (scheme == "https") ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
    DWORD flags = (scheme == "https") ? (INTERNET_FLAG_RELOAD | INTERNET_FLAG_SECURE) : INTERNET_FLAG_RELOAD;

    HINTERNET hInternet = InternetOpenA("fcc-lua/1.0", INTERNET_OPEN_TYPE_DIRECT, NULL, NULL, 0);
    if (!hInternet) { err = "InternetOpen failed"; return false; }
    if (timeoutMs > 0) {
        InternetSetOptionA(hInternet, INTERNET_OPTION_CONNECT_TIMEOUT, &timeoutMs, sizeof(timeoutMs));
        InternetSetOptionA(hInternet, INTERNET_OPTION_SEND_TIMEOUT, &timeoutMs, sizeof(timeoutMs));
    }
    if (recvTimeoutMs > 0)
        InternetSetOptionA(hInternet, INTERNET_OPTION_RECEIVE_TIMEOUT, &recvTimeoutMs, sizeof(recvTimeoutMs));
    HINTERNET hConnect = InternetConnectA(hInternet, host.c_str(), port, NULL, NULL,
                                          INTERNET_SERVICE_HTTP, 0, 0);
    if (!hConnect) { InternetCloseHandle(hInternet); err = "InternetConnect failed"; return false; }
    HINTERNET hRequest = HttpOpenRequestA(hConnect, method.c_str(), path.c_str(), NULL, NULL, NULL, flags, 0);
    if (!hRequest) {
        InternetCloseHandle(hConnect); InternetCloseHandle(hInternet);
        err = "HttpOpenRequest failed"; return false;
    }

    for (auto& h : headers) {
        if (h.first.empty() || h.second.empty()) continue;
        std::string hdr = h.first + ": " + h.second + "\r\n";
        HttpAddRequestHeadersA(hRequest, hdr.c_str(), (DWORD)-1, HTTP_ADDREQ_FLAG_ADD);
    }

    BOOL ok = HttpSendRequestA(hRequest, NULL, 0,
                               (LPVOID)(postData.empty() ? NULL : postData.data()),
                               (DWORD)postData.size());
    body.clear();
    if (ok) {
        char buf[16384];
        DWORD bytesRead;
        while (InternetReadFile(hRequest, buf, sizeof(buf), &bytesRead) && bytesRead > 0)
            body.append(buf, bytesRead);
    } else {
        err = "HttpSendRequest failed";
    }
    InternetCloseHandle(hRequest);
    InternetCloseHandle(hConnect);
    InternetCloseHandle(hInternet);
    return ok != FALSE;
}

// Collect {string->string} headers from Lua table at idx (does not touch stack)
static std::vector<std::pair<std::string, std::string>> luaHeadersToVec(lua_State* L, int idx) {
    std::vector<std::pair<std::string, std::string>> out;
    if (lua_isnoneornil(L, idx)) return out;
    lua_pushnil(L);
    while (lua_next(L, idx)) {
        const char* key = lua_tostring(L, -2);
        const char* val = lua_tostring(L, -1);
        if (key && val) out.push_back({key, val});
        lua_pop(L, 1);
    }
    return out;
}

// ---- v30: async HTTP — dedicated thread + pure-Lua coroutine dispatch ----
// Design: C functions NEVER yield. Lua coroutines use native
// coroutine.yield(); the worker thread pumps completed results into a Lua
// dispatcher function (__fcc_http_dispatch) via pcall — all coroutine
// resume/yield stay in Lua semantics, immune to LuaJIT C-yield boundary
// pitfalls ("attempt to yield across C-call boundary").
struct HttpJob {
    uint64_t id = 0;
    std::string method, url, postData;
    std::vector<std::pair<std::string, std::string>> headers;
    bool isDir = false;     // v31: async directory listing job (explorer editor baseline)
    std::string dir;
};
struct HttpJobResult {
    uint64_t id = 0;
    bool ok = false;
    std::string body, err;
};

// v31: async directory listing core — runs on the HTTP worker thread so a
// slow dir scan (network/HDD, thousands of entries) never stalls the render
// thread. g_host->list_files is thread-safe (cb_list_files → vfsListDir uses
// local state + pack-internal mutex). Buffer protocol: stack 8K fast path →
// single 2MB heap (sync binding l_list_files stays 64K..1M for parity).
static bool listDirPerform(const std::string& dir, std::string& body, std::string& err) {
    if (!g_host || !g_host->list_files) { err = "list_files not available"; return false; }
    // 每次宿主回调都会全量重扫目录(vfsListDir 无缓存), 步数越少越好:
    // stack 8K 快路径(小目录) → 一次 2MB 堆(百万条级以内), 共最多 2 次扫描。
    auto t0 = std::chrono::steady_clock::now();
    char stackBuf[8192];
    int n = g_host->list_files(dir.c_str(), "*", stackBuf, sizeof(stackBuf));
    if (n < 0) {
        std::vector<char> heap(2 * 1024 * 1024);
        n = g_host->list_files(dir.c_str(), "*", heap.data(), (int)heap.size());
        if (n >= 0) body.assign(heap.data());
    } else {
        body.assign(stackBuf);
    }
    double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count();
    if (n >= 0) {
        if (g_host && g_host->log)
            g_host->log("[Lua] list_dir_async: %d entries, %.1f ms (%s)",
                        n, ms, dir.c_str());
        return true;
    }
    err = "directory listing failed or JSON > 2MB";
    if (g_host && g_host->log)
        g_host->log("[Lua] list_dir_async FAILED after %.1f ms: %s", ms, dir.c_str());
    return false;
}

static std::deque<HttpJob> g_httpJobs;
static std::mutex g_httpJobsMutex;
static std::condition_variable g_httpJobsCV;
static std::deque<HttpJobResult> g_httpResults;
static std::mutex g_httpResultsMutex;
static std::thread g_httpThread;
static std::atomic<bool> g_httpThreadRunning{false};
static std::atomic<uint64_t> g_httpNextJobId{1};

static void httpThreadFunc() {
    while (g_httpThreadRunning.load()) {
        HttpJob job;
        {
            std::unique_lock<std::mutex> lk(g_httpJobsMutex);
            g_httpJobsCV.wait_for(lk, std::chrono::milliseconds(50),
                [] { return !g_httpJobs.empty() || !g_httpThreadRunning.load(); });
            if (!g_httpThreadRunning.load()) break;
            if (g_httpJobs.empty()) continue;
            job = std::move(g_httpJobs.front());
            g_httpJobs.pop_front();
        }
        HttpJobResult r;
        r.id = job.id;
        if (job.isDir)
            r.ok = listDirPerform(job.dir, r.body, r.err);
        else
            r.ok = wininetPerform(job.method, job.url, job.postData, job.headers,
                                  10000, 20000, r.body, r.err);
        {std::lock_guard<std::mutex> lk(g_httpResultsMutex);
         g_httpResults.push_back(std::move(r));}
    }
}

// http_async_start(method, url [, post_data [, headers_table]]) → job_id
// Enqueue on the HTTP thread; returns immediately (never blocks).
static int l_http_async_start(lua_State* L) {
    HttpJob job;
    job.id = g_httpNextJobId.fetch_add(1);
    job.method = luaL_checkstring(L, 1);
    job.url = luaL_checkstring(L, 2);
    size_t dataLen;
    const char* postData = luaL_optlstring(L, 3, "", &dataLen);
    job.postData.assign(postData ? postData : "", dataLen);
    job.headers = luaHeadersToVec(L, 4);
    {std::lock_guard<std::mutex> lk(g_httpJobsMutex);
     g_httpJobs.push_back(std::move(job));}
    g_httpJobsCV.notify_one();
    lua_pushinteger(L, (lua_Integer)job.id);
    return 1;
}

// list_dir_async_start(dir) → job_id (v31: async directory listing)
// Enqueued on the HTTP worker thread; result delivered to the waiting
// coroutine through the same pump/dispatch path as async HTTP. Never blocks.
static int l_list_dir_async_start(lua_State* L) {
    HttpJob job;
    job.id = g_httpNextJobId.fetch_add(1);
    job.isDir = true;
    job.dir = luaL_checkstring(L, 1);
    {std::lock_guard<std::mutex> lk(g_httpJobsMutex);
     g_httpJobs.push_back(std::move(job));}
    g_httpJobsCV.notify_one();
    lua_pushinteger(L, (lua_Integer)job.id);
    return 1;
}

// Install the Lua-side dispatcher used by pumpHttpResultsLocked:
//   __fcc_http_dispatch(job_id, ok, body_or_err [, err]) — defined in Lua
// (bootstrapped inline C — LUA_ASYNC_BOOTSTRAP, installed at state creation).
static int g_httpDispatchRef = LUA_NOREF;

static void installHttpDispatcherFromGlobal(lua_State* L) {
    if (g_httpDispatchRef != LUA_NOREF) return;
    lua_getglobal(L, "__fcc_http_dispatch");
    if (lua_isfunction(L, -1))
        g_httpDispatchRef = luaL_ref(L, LUA_REGISTRYINDEX);
    else
        lua_pop(L, 1);
}

// Pump completed HTTP results on the WORKER thread (g_luaRenderMutex held):
// deliver each result to the Lua dispatcher under pcall protection.
static void pumpHttpResultsLocked(lua_State* L) {
    if (g_httpDispatchRef == LUA_NOREF) {
        installHttpDispatcherFromGlobal(L);
        if (g_httpDispatchRef == LUA_NOREF) {
            // No dispatcher installed → drop results (no script uses async yet)
            std::lock_guard<std::mutex> lk(g_httpResultsMutex);
            g_httpResults.clear();
            return;
        }
    }
    std::deque<HttpJobResult> results;
    {std::lock_guard<std::mutex> lk(g_httpResultsMutex);
     results.swap(g_httpResults);}
    for (auto& r : results) {
        int top = lua_gettop(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, g_httpDispatchRef);
        lua_pushinteger(L, (lua_Integer)r.id);
        if (r.ok) {
            lua_pushboolean(L, 1);
            lua_pushlstring(L, r.body.c_str(), r.body.size());
        } else {
            lua_pushboolean(L, 0);
            lua_pushlstring(L, r.err.c_str(), r.err.size());
        }
        if (lua_pcall(L, 3, 0, 0) != LUA_OK) {
            const char* e = lua_tostring(L, -1);
            luaLog("[Lua] http dispatch error: %s", e ? e : "(unknown)");
        }
        lua_settop(L, top);
    }
}

// Bootstrap the pure-Lua async layer ONCE at state creation (before any
// script loads): defines fcc.async / fcc.http_get_async / fcc.http_post_async
// and the internal __fcc_http_dispatch used by pumpHttpResultsLocked.
// All coroutine operations stay in Lua semantics (no C-yield).
static const char* LUA_ASYNC_BOOTSTRAP =
"__fcc_http_waiters = {}  -- job_id -> coroutine\n"
"function __fcc_http_dispatch(job_id, ok, body_or_err)\n"
"  local co = __fcc_http_waiters[job_id]\n"
"  if not co then return end\n"
"  __fcc_http_waiters[job_id] = nil\n"
"  local okr, err = coroutine.resume(co, ok, body_or_err)\n"
"  if not okr then fcc.log('[Lua] async coroutine error: ' .. tostring(err)) end\n"
"end\n"
"function fcc.__http_wait(job_id)\n"
"  __fcc_http_waiters[job_id] = coroutine.running()\n"
"  local ok, body_or_err = coroutine.yield(job_id)\n"
"  -- Align with sync http_get/http_post semantics: body, err\n"
"  if ok then return body_or_err, nil end\n"
"  return nil, body_or_err\n"
"end\n"
"function fcc.async(fn)\n"
"  local co = coroutine.create(function(...) return fn(...) end)\n"
"  local okr, err = coroutine.resume(co)\n"
"  if not okr then fcc.log('[Lua] async error: ' .. tostring(err)) return false end\n"
"  return true\n"
"end\n"
"function fcc.http_get_async(url, headers)\n"
"  if coroutine.running() == nil then\n"
"    return nil, 'http_get_async must run inside fcc.async coroutine'\n"
"  end\n"
"  local job = fcc.http_async_start('GET', url, nil, headers)\n"
"  return fcc.__http_wait(job)\n"
"end\n"
"function fcc.http_post_async(url, data, headers)\n"
"  if coroutine.running() == nil then\n"
"    return nil, 'http_post_async must run inside fcc.async coroutine'\n"
"  end\n"
"  local job = fcc.http_async_start('POST', url, data, headers)\n"
"  return fcc.__http_wait(job)\n"
"end\n"
"function fcc.list_files_async(dir)\n"
"  if coroutine.running() == nil then\n"
"    return nil, 'list_files_async must run inside fcc.async coroutine'\n"
"  end\n"
"  local job = fcc.list_dir_async_start(dir)\n"
"  if not job then return nil, 'list_dir_async_start unavailable' end\n"
"  return fcc.__http_wait(job)\n"
"end\n";

static void installAsyncBootstrap(lua_State* L) {
    int r = luaL_dostring(L, LUA_ASYNC_BOOTSTRAP);
    if (r != LUA_OK) {
        const char* e = lua_tostring(L, -1);
        luaLog("[Lua] async bootstrap error: %s", e ? e : "(unknown)");
        lua_pop(L, 1);
        return;
    }
    installHttpDispatcherFromGlobal(L);
}

// http_get(url [, headers_table]) → body_string or nil, error_string (synchronous)
static int l_http_get(lua_State* L) {
    const char* url = luaL_checkstring(L, 1);
    bool hasHeaders = !lua_isnoneornil(L, 2);
    if (hasHeaders) luaL_checktype(L, 2, LUA_TTABLE);
    std::string body, err;
    bool ok = wininetPerform("GET", url, "", luaHeadersToVec(L, 2), 0, 0, body, err);
    if (!ok) { lua_pushnil(L); lua_pushlstring(L, err.c_str(), err.size()); return 2; }
    lua_pushlstring(L, body.c_str(), body.size());
    return 1;
}

// http_post(url, post_data [, headers_table]) → body_string or nil, error_string (synchronous)
static int l_http_post(lua_State* L) {
    const char* url = luaL_checkstring(L, 1);
    size_t dataLen;
    const char* postData = luaL_optlstring(L, 2, "", &dataLen);
    std::string body, err;
    bool ok = wininetPerform("POST", url,
                             std::string(postData ? postData : "", dataLen),
                             luaHeadersToVec(L, 3), 0, 0, body, err);
    if (!ok) { lua_pushnil(L); lua_pushlstring(L, err.c_str(), err.size()); return 2; }
    lua_pushlstring(L, body.c_str(), body.size());
    return 1;
}
#else
static int l_http_get(lua_State* L) { lua_pushnil(L); lua_pushstring(L, "HTTP not supported on this platform"); return 2; }
static int l_http_post(lua_State* L) { lua_pushnil(L); lua_pushstring(L, "HTTP not supported on this platform"); return 2; }
static int l_http_async_start(lua_State* L) { lua_pushnil(L); lua_pushstring(L, "HTTP not supported on this platform"); return 2; }
static int l_list_dir_async_start(lua_State* L) { lua_pushnil(L); lua_pushstring(L, "directory listing not supported on this platform"); return 2; }
static void httpThreadFunc() {}
static void pumpHttpResultsLocked(lua_State*) {}
static void installHttpDispatcherFromGlobal(lua_State*) {}
static void installAsyncBootstrap(lua_State* L) {
    // Pure-Lua async layer still installs (coroutine machinery is portable);
    // http_async_start returns nil → async calls fail gracefully.
    static const char* LUA_ASYNC_BOOTSTRAP =
    "__fcc_http_waiters = {}\n"
    "function __fcc_http_dispatch(job_id, ok, body_or_err)\n"
    "  local co = __fcc_http_waiters[job_id]\n"
    "  if not co then return end\n"
    "  __fcc_http_waiters[job_id] = nil\n"
    "  local okr, err = coroutine.resume(co, ok, body_or_err)\n"
    "  if not okr then fcc.log('[Lua] async coroutine error: ' .. tostring(err)) end\n"
    "end\n"
    "function fcc.__http_wait(job_id)\n"
    "  __fcc_http_waiters[job_id] = coroutine.running()\n"
    "  return coroutine.yield(job_id)\n"
    "end\n"
    "function fcc.async(fn)\n"
    "  local co = coroutine.create(function(...) return fn(...) end)\n"
    "  local okr, err = coroutine.resume(co)\n"
    "  if not okr then fcc.log('[Lua] async error: ' .. tostring(err)) return false end\n"
    "  return true\n"
    "end\n"
    "function fcc.http_get_async(url, headers)\n"
    "  if coroutine.running() == nil then return nil, 'http_get_async must run inside fcc.async coroutine' end\n"
    "  local job = fcc.http_async_start('GET', url, nil, headers)\n"
    "  if not job then return nil, 'HTTP not supported on this platform' end\n"
    "  return fcc.__http_wait(job)\n"
    "end\n"
    "function fcc.http_post_async(url, data, headers)\n"
    "  if coroutine.running() == nil then return nil, 'http_post_async must run inside fcc.async coroutine' end\n"
    "  local job = fcc.http_async_start('POST', url, data, headers)\n"
    "  if not job then return nil, 'HTTP not supported on this platform' end\n"
    "  return fcc.__http_wait(job)\n"
    "end\n"
    "function fcc.list_files_async(dir)\n"
    "  if coroutine.running() == nil then return nil, 'list_files_async must run inside fcc.async coroutine' end\n"
    "  local job = fcc.list_dir_async_start(dir)\n"
    "  if not job then return nil, 'list_dir_async_start unavailable' end\n"
    "  return fcc.__http_wait(job)\n"
    "end\n";
    int r = luaL_dostring(L, LUA_ASYNC_BOOTSTRAP);
    if (r != LUA_OK) {
        const char* e = lua_tostring(L, -1);
        luaLog("[Lua] async bootstrap error: %s", e ? e : "(unknown)");
        lua_pop(L, 1);
    }
}
#endif

// ============================================================================
// File IO functions for Lua
// ============================================================================

static bool hostVfsRead(const char* path, std::string& out) {
    if (!path || !g_host || g_host->version < 32 || !g_host->vfs_read) return false;
    int sz = 0;
    int r = g_host->vfs_read(path, nullptr, 0, &sz);
    if (r == 0 || r < 0) return false;
    if (sz <= 0) { out.clear(); return true; }
    out.assign((size_t)sz, '\0');
    int got = 0;
    r = g_host->vfs_read(path, &out[0], sz, &got);
    if (r != 1) { out.clear(); return false; }
    if (got >= 0 && got < sz) out.resize((size_t)got);
    return true;
}

static bool hostVfsExists(const char* path) {
    if (!path || !g_host || g_host->version < 32 || !g_host->vfs_exists) return false;
    return g_host->vfs_exists(path) == 1;
}

static bool hostVfsStat(const char* path, int64_t& mtime, int64_t& size) {
    if (!path || !g_host || g_host->version < 32 || !g_host->vfs_stat) return false;
    return g_host->vfs_stat(path, &mtime, &size) == 1;
}

// read_file(path) → string or nil
static int l_read_file(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    const bool ioAllowed = pluginIoAllowed(path, false);
#ifdef _WIN32
    // UTF-8 → UTF-16 for Windows path support (Chinese/Unicode)
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
    if (wlen <= 0) { lua_pushnil(L); return 1; }
    std::wstring wpath(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath.data(), wlen);
    FILE* f = ioAllowed ? fcc::wfopen(wpath.c_str(), L"rb") : nullptr;
#else
    FILE* f = ioAllowed ? fcc::fileOpen(path, "rb") : nullptr;
#endif
    if (!f) {
        // 仅白名单通过时保留VFS回退(相对资源寻址; vfsRead首级可直读磁盘,
        // 拒绝路径不得经VFS绕过 #3367)
        std::string buf;
        if (ioAllowed && hostVfsRead(path, buf)) {
            lua_pushlstring(L, buf.data(), buf.size());
            return 1;
        }
        lua_pushnil(L);
        if (!ioAllowed)
            lua_pushfstring(L, "io blocked by security policy: %s", path);
        return ioAllowed ? 1 : 2;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); lua_pushnil(L); return 1; }
    std::string buf(sz, '\0');
    size_t rd = fread(&buf[0], 1, sz, f);
    fclose(f);
    buf.resize(rd);
    lua_pushlstring(L, buf.c_str(), buf.size());
    return 1;
}

// write_file(path, data) → true or nil
static int l_write_file(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    size_t len;
    const char* data = luaL_checklstring(L, 2, &len);
    if (!pluginIoAllowed(path, true)) {
        lua_pushnil(L);
        lua_pushfstring(L, "io blocked by security policy: %s", path);
        return 2;
    }
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
    if (wlen <= 0) { lua_pushnil(L); return 1; }
    std::wstring wpath(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath.data(), wlen);
    FILE* f = fcc::wfopen(wpath.c_str(), L"wb");
#else
    FILE* f = fcc::fileOpen(path, "wb");
#endif
    if (!f) { lua_pushnil(L); return 1; }
    fwrite(data, 1, len, f);
    fclose(f);
    lua_pushboolean(L, 1);
    return 1;
}

// file_exists(path) → bool
static int l_file_exists(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    if (!pluginIoAllowed(path, false)) {  // v54: 拒绝(vfsExists含readDisk直读,拒绝路径不得经VFS探测)
        lua_pushboolean(L, 0);
        return 1;
    }
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
    if (wlen <= 0) { lua_pushboolean(L, 0); return 1; }
    std::wstring wpath(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath.data(), wlen);
    DWORD attr = GetFileAttributesW(wpath.c_str());
    bool ok = attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
    if (!ok) ok = hostVfsExists(path);
    lua_pushboolean(L, ok);
#else
    FILE* f = fcc::fileOpen(path, "rb");
    if (f) { fclose(f); lua_pushboolean(L, 1); }
    else lua_pushboolean(L, hostVfsExists(path) ? 1 : 0);
#endif
    return 1;
}

// file_stat(path) → {mtime=unix秒, size=字节} or nil (扩展资源指纹缓存,
// 素材变更检测无需再读全文件; write_time精度=秒, 与资源热重载FileSig同语义)
static int l_file_stat(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    if (!pluginIoAllowed(path, false)) {  // v54: 拒绝(vfsStat含readDisk直读,拒绝路径不得经VFS探测)
        lua_pushnil(L);
        return 1;
    }
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
    if (wlen <= 0) { lua_pushnil(L); return 1; }
    std::wstring wpath(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath.data(), wlen);
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(wpath.c_str(), GetFileExInfoStandard, &fa) ||
        (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        int64_t mt = 0, sz = 0;
        if (!hostVfsStat(path, mt, sz)) { lua_pushnil(L); return 1; }
        lua_createtable(L, 0, 2);
        lua_pushinteger(L, (lua_Integer)mt);
        lua_setfield(L, -2, "mtime");
        lua_pushinteger(L, (lua_Integer)sz);
        lua_setfield(L, -2, "size");
        return 1;
    }
    // FILETIME(100ns, 1601纪元) → unix秒
    ULARGE_INTEGER ft;
    ft.HighPart = fa.ftLastWriteTime.dwHighDateTime;
    ft.LowPart = fa.ftLastWriteTime.dwLowDateTime;
    long long mtime = (long long)((ft.QuadPart / 10000000ULL) - 11644473600ULL);
    ULARGE_INTEGER sz;
    sz.HighPart = fa.nFileSizeHigh;
    sz.LowPart = fa.nFileSizeLow;
    lua_createtable(L, 0, 2);
    lua_pushinteger(L, (lua_Integer)mtime);
    lua_setfield(L, -2, "mtime");
    lua_pushinteger(L, (lua_Integer)sz.QuadPart);
    lua_setfield(L, -2, "size");
#else
    struct stat st;
    if (stat(path, &st) != 0 || S_ISDIR(st.st_mode)) {
        int64_t mt = 0, sz = 0;
        if (!hostVfsStat(path, mt, sz)) { lua_pushnil(L); return 1; }
        lua_createtable(L, 0, 2);
        lua_pushinteger(L, (lua_Integer)mt);
        lua_setfield(L, -2, "mtime");
        lua_pushinteger(L, (lua_Integer)sz);
        lua_setfield(L, -2, "size");
        return 1;
    }
    lua_createtable(L, 0, 2);
    lua_pushinteger(L, (lua_Integer)st.st_mtime);
    lua_setfield(L, -2, "mtime");
    lua_pushinteger(L, (lua_Integer)st.st_size);
    lua_setfield(L, -2, "size");
#endif
    return 1;
}

// ============================================================================
// Music tag reader: extract TITLE and ARTIST from file tags
// Supports: FLAC (Vorbis comment), MP3 (ID3v2), M4A/MP4 (atoms), OGG
// ============================================================================

// Read file into vector (Windows UTF-8 path safe)
static bool readFileVec(const std::string& path, std::vector<uint8_t>& out) {
    return fileio::readWholeFile(path, out);
}

// Decode ID3 text field (encoding: 0=ISO-8859-1, 1=UTF-16+BOM, 2=UTF-16BE, 3=UTF-8)
static std::string decodeID3Text(const uint8_t* data, size_t len, uint8_t enc) {
    if (len == 0) return "";
    if (enc == 3) return std::string((const char*)data, len);
    if (enc == 0) {
        std::string r; r.reserve(len * 2);
        for (size_t i = 0; i < len; i++) {
            if (data[i] < 0x80) r += (char)data[i];
            else { r += (char)(0xC0 | (data[i] >> 6)); r += (char)(0x80 | (data[i] & 0x3F)); }
        }
        return r;
    }
    // UTF-16
    bool be = (enc == 2);
    if (enc == 1 && len >= 2) {
        if (data[0] == 0xFF && data[1] == 0xFE) { data += 2; len -= 2; be = false; }
        else if (data[0] == 0xFE && data[1] == 0xFF) { data += 2; len -= 2; be = true; }
    }
    std::string r;
    for (size_t i = 0; i + 1 < len; i += 2) {
        uint16_t cp = be ? (data[i] << 8) | data[i+1] : data[i] | (data[i+1] << 8);
        if (cp < 0x80) r += (char)cp;
        else if (cp < 0x800) { r += (char)(0xC0|(cp>>6)); r += (char)(0x80|(cp&0x3F)); }
        else { r += (char)(0xE0|(cp>>12)); r += (char)(0x80|((cp>>6)&0x3F)); r += (char)(0x80|(cp&0x3F)); }
    }
    return r;
}

// Read TITLE and ARTIST from FLAC Vorbis comment
static void readFlacTags(const uint8_t* d, size_t n, std::string& title, std::string& artist) {
    if (n < 4 || d[0]!='f'||d[1]!='L'||d[2]!='a'||d[3]!='C') return;
    size_t pos = 4;
    while (pos + 4 <= n) {
        bool last = (d[pos] & 0x80) != 0;
        uint8_t bt = d[pos] & 0x7F;
        uint32_t bl = (d[pos+1]<<16)|(d[pos+2]<<8)|d[pos+3];
        if (pos+4+bl > n) break;
        if (bt == 4) { // VORBIS_COMMENT
            const uint8_t* bd = d + pos + 4;
            if (bl < 4) break;
            uint32_t vlen = *(uint32_t*)bd;
            size_t cp = 4 + vlen;
            if (cp + 4 > bl) break;
            uint32_t cc = *(uint32_t*)(bd + cp); cp += 4;
            for (uint32_t i = 0; i < cc && cp + 4 <= bl; i++) {
                uint32_t cl = *(uint32_t*)(bd + cp); cp += 4;
                if (cp + cl > bl) break;
                std::string cm((const char*)(bd+cp), cl); cp += cl;
                size_t eq = cm.find('=');
                if (eq == std::string::npos) continue;
                std::string key = cm.substr(0, eq);
                std::string val = cm.substr(eq+1);
                // Uppercase compare
                std::string ku; for (char c : key) ku += (char)toupper((unsigned char)c);
                if (ku == "TITLE" && title.empty()) title = val;
                else if (ku == "ARTIST" && artist.empty()) artist = val;
            }
            return;
        }
        if (last) break;
        pos += 4 + bl;
    }
}

// Read TITLE and ARTIST from MP3 ID3v2 (TIT2/TPE1)
static void readMP3Tags(const uint8_t* d, size_t n, std::string& title, std::string& artist) {
    if (n < 10 || d[0]!='I'||d[1]!='D'||d[2]!='3') return;
    uint8_t ver = d[3];
    uint8_t flags = d[5];
    uint32_t tagSz = (d[6]<<21)|(d[7]<<14)|(d[8]<<7)|d[9];
    size_t total = 10 + tagSz;
    if (total > n) total = n;
    size_t pos = 10;
    if (flags & 0x40) { // extended header
        uint32_t esz = (ver>=4) ? ((d[pos]<<21)|(d[pos+1]<<14)|(d[pos+2]<<7)|d[pos+3])
                                : ((d[pos]<<24)|(d[pos+1]<<16)|(d[pos+2]<<8)|d[pos+3]);
        pos += 4 + esz;
    }
    while (pos + 10 <= total) {
        char fid[5] = {0}; memcpy(fid, d+pos, 4);
        bool valid = true;
        for (int i = 0; i < 4; i++) { char c = fid[i]; if (!((c>='A'&&c<='Z')||(c>='0'&&c<='9'))) { valid=false; break; } }
        if (!valid || fid[0]==0) break;
        uint32_t fsz = (ver>=4) ? ((d[pos+4]<<21)|(d[pos+5]<<14)|(d[pos+6]<<7)|d[pos+7])
                                : ((d[pos+4]<<24)|(d[pos+5]<<16)|(d[pos+6]<<8)|d[pos+7]);
        if (fsz == 0) { pos += 10; continue; }
        size_t fdo = pos + 10;
        if (fdo + fsz > total) break;
        if (fsz >= 1) {
            uint8_t enc = d[fdo];
            std::string text = decodeID3Text(d + fdo + 1, fsz - 1, enc);
            if (strcmp(fid,"TIT2")==0 && title.empty()) title = text;
            else if (strcmp(fid,"TPE1")==0 && artist.empty()) artist = text;
        }
        pos = fdo + fsz;
    }
}

// Read TITLE and ARTIST from M4A/MP4 (©nam/©ART atoms)
static void readM4ATags(const uint8_t* d, size_t n, std::string& title, std::string& artist) {
    // Recursive atom search: find 'moov' > 'udta' > 'ilst' > ©nam/©ART
    auto findAtom = [&](size_t start, size_t end, const char type[4], size_t& dataStart, size_t& dataEnd) -> bool {
        size_t pos = start;
        while (pos + 8 <= end) {
            uint32_t sz = (d[pos]<<24)|(d[pos+1]<<16)|(d[pos+2]<<8)|d[pos+3];
            if (sz < 8 || pos+sz > end) return false;
            if (memcmp(d+pos+4, type, 4) == 0) { dataStart = pos+8; dataEnd = pos+sz; return true; }
            pos += sz;
        }
        return false;
    };
    size_t moovS, moovE; if (!findAtom(0, n, "moov", moovS, moovE)) return;
    size_t udtaS, udtaE; if (!findAtom(moovS, moovE, "udta", udtaS, udtaE)) return;
    size_t ilstS, ilstE; if (!findAtom(udtaS, udtaE, "ilst", ilstS, ilstE)) return;
    // ©nam = 0xA96E616D, ©ART = 0xA9415254
    char namType[4] = {(char)0xA9,'n','a','m'};
    char artType[4] = {(char)0xA9,'A','R','T'};
    size_t tagS, tagE;
    if (findAtom(ilstS, ilstE, namType, tagS, tagE)) {
        // Inside ©nam, find 'data' atom: flags(4) + reserved(4) + text
        size_t dS, dE;
        if (findAtom(tagS, tagE, "data", dS, dE)) {
            if (dS + 8 <= dE) title = std::string((const char*)(d+dS+8), dE-dS-8);
        }
    }
    if (findAtom(ilstS, ilstE, artType, tagS, tagE)) {
        size_t dS, dE;
        if (findAtom(tagS, tagE, "data", dS, dE)) {
            if (dS + 8 <= dE) artist = std::string((const char*)(d+dS+8), dE-dS-8);
        }
    }
}

// Read TITLE and ARTIST from OGG Vorbis comment
static void readOGGTags(const uint8_t* d, size_t n, std::string& title, std::string& artist) {
    for (size_t i = 0; i + 7 < n; i++) {
        if (d[i]==3 && d[i+1]=='v'&&d[i+2]=='o'&&d[i+3]=='r'&&d[i+4]=='b'&&d[i+5]=='i'&&d[i+6]=='s') {
            const uint8_t* bd = d + i + 7;
            size_t avail = n - i - 7;
            if (avail < 4) break;
            uint32_t vlen = *(uint32_t*)bd;
            size_t cp = 4 + vlen;
            if (cp + 4 > avail) break;
            uint32_t cc = *(uint32_t*)(bd + cp); cp += 4;
            for (uint32_t j = 0; j < cc && cp + 4 <= avail; j++) {
                uint32_t cl = *(uint32_t*)(bd+cp); cp += 4;
                if (cp + cl > avail) break;
                std::string cm((const char*)(bd+cp), cl); cp += cl;
                size_t eq = cm.find('=');
                if (eq == std::string::npos) continue;
                std::string key = cm.substr(0, eq), val = cm.substr(eq+1);
                std::string ku; for (char c : key) ku += (char)toupper((unsigned char)c);
                if (ku == "TITLE" && title.empty()) title = val;
                else if (ku == "ARTIST" && artist.empty()) artist = val;
            }
            return;
        }
    }
}

// read_music_tags(path) → title, artist (or nil if unsupported format)
static int l_read_music_tags(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    if (!pluginIoAllowed(path, false)) {  // v54: 媒体标签读取白名单
        lua_pushnil(L);
        lua_pushfstring(L, "io blocked by security policy: %s", path);
        return 2;
    }
    std::vector<uint8_t> data;
    if (!readFileVec(path, data)) { lua_pushnil(L); return 1; }

    // Get extension
    std::string ext;
    const char* dot = strrchr(path, '.');
    if (dot) { ext = dot; for (auto& c : ext) c = (char)tolower((unsigned char)c); }

    std::string title, artist;
    if (ext == ".flac") readFlacTags(data.data(), data.size(), title, artist);
    else if (ext == ".mp3") readMP3Tags(data.data(), data.size(), title, artist);
    else if (ext == ".m4a" || ext == ".mp4") readM4ATags(data.data(), data.size(), title, artist);
    else if (ext == ".ogg" || ext == ".oga") readOGGTags(data.data(), data.size(), title, artist);
    else { lua_pushnil(L); return 1; }

    lua_pushstring(L, title.c_str());
    lua_pushstring(L, artist.c_str());
    return 2;
}

// url_encode(string) → encoded string
static int l_url_encode(lua_State* L) {
    const char* s = luaL_checkstring(L, 1);
    std::string out;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            out += (char)*p;
        } else if (*p == ' ') {
            out += '+';
        } else {
            char buf[4];
            snprintf(buf, sizeof(buf), "%%%02X", *p);
            out += buf;
        }
    }
    lua_pushstring(L, out.c_str());
    return 1;
}

// base64_decode(string) → decoded string
static int l_base64_decode(lua_State* L) {
    size_t len;
    const char* src = luaL_checklstring(L, 1, &len);
    // 原语义: 非法字符跳过, 遇 '=' 停止(#3301 → b64_util 统一实现)
    static const b64::DecodeOpts kLuaB64 = [] {
        b64::DecodeOpts o;
        o.stopAtPad = true;
        o.skipIllegal = true;
        return o;
    }();
    std::string out;
    b64::decode(std::string(src, len), out, kLuaB64);
    lua_pushlstring(L, out.c_str(), out.size());
    return 1;
}

// ============================================================================
// fcc Lua module — wraps FccHostApi callbacks
// ============================================================================

// ---- Config ----
static int l_config_get(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    const char* typ = luaL_optstring(L, 2, "string");
    if (strcmp(typ, "float") == 0)
        lua_pushnumber(L, g_host->config_get_float(key));
    else if (strcmp(typ, "int") == 0)
        lua_pushinteger(L, g_host->config_get_int(key));
    else if (strcmp(typ, "bool") == 0)
        lua_pushboolean(L, g_host->config_get_bool(key));
    else {
        const char* v = g_host->config_get_string(key);
        if (v) lua_pushstring(L, v); else lua_pushnil(L);
    }
    return 1;
}
static int l_config_set(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    int t = lua_type(L, 2);
    if (t == LUA_TBOOLEAN)
        g_host->config_set_bool(key, lua_toboolean(L, 2));
    else if (t == LUA_TNUMBER) {
        double nv = lua_tonumber(L, 2);
        if (nv == (double)(int)nv)
            g_host->config_set_int(key, (int)nv);
        else
            g_host->config_set_float(key, (float)nv);
    }
    return 0;
}

// ---- Viewer ----
static int l_viewer_get_scale(lua_State* L) { lua_pushnumber(L, g_host->viewer_get_scale()); return 1; }
static int l_viewer_set_scale(lua_State* L) { g_host->viewer_set_scale((float)luaL_checknumber(L, 1)); return 0; }
static int l_viewer_set_scale_direct(lua_State* L) { g_host->viewer_set_scale_direct((float)luaL_checknumber(L, 1)); return 0; }
static int l_viewer_get_offset(lua_State* L) { lua_pushnumber(L, g_host->viewer_get_offset_x()); lua_pushnumber(L, g_host->viewer_get_offset_y()); return 2; }
static int l_viewer_set_offset(lua_State* L) { g_host->viewer_set_offset((float)luaL_checknumber(L, 1), (float)luaL_checknumber(L, 2)); return 0; }
static int l_viewer_set_dragging(lua_State* L) { g_host->viewer_set_dragging(lua_toboolean(L,1)); return 0; }   // v50 (#2946 取证)
static int l_viewer_inject_cursor(lua_State* L) { g_host->viewer_inject_cursor((float)luaL_checknumber(L, 1), (float)luaL_checknumber(L, 2), lua_toboolean(L,3)); return 0; }   // v52 (#2946二轮取证)
// (#2946取证) RPC合成拖拽三段沿 — input_handler主线程每帧消费队列执行真实
// 按下/移动/松开实现(fccDragBeginAt/fccDragMoveTo), 与真实键鼠同公式同路径
static int l_viewer_drag_press(lua_State* L) { g_host->viewer_drag_press(lua_tonumber(L,1), lua_tonumber(L,2)); return 0; }
static int l_viewer_drag_move(lua_State* L) { g_host->viewer_drag_move(lua_tonumber(L,1), lua_tonumber(L,2)); return 0; }
static int l_viewer_drag_release(lua_State* L) { g_host->viewer_drag_release(); return 0; }
static int l_viewer_get_rotation(lua_State* L) { lua_pushinteger(L, g_host->viewer_get_rotation()); return 1; }
static int l_viewer_set_rotation(lua_State* L) { g_host->viewer_set_rotation((int)luaL_checkinteger(L, 1)); return 0; }
static int l_viewer_get_screen_size(lua_State* L) { int w,h; g_host->viewer_get_screen_size(&w,&h); lua_pushinteger(L,w); lua_pushinteger(L,h); return 2; }
static int l_viewer_get_image_size(lua_State* L) { int w,h; g_host->viewer_get_image_size(&w,&h); lua_pushinteger(L,w); lua_pushinteger(L,h); return 2; }
static int l_viewer_get_current_source(lua_State* L) { const char* s=g_host->viewer_get_current_source(); if(s) lua_pushstring(L,s); else lua_pushnil(L); return 1; }
static int l_viewer_navigate(lua_State* L) { g_host->viewer_navigate((int)luaL_checkinteger(L,1)); return 0; }
static int l_viewer_get_base_size(lua_State* L) { float w,h; g_host->viewer_get_base_size(&w,&h); lua_pushnumber(L,w); lua_pushnumber(L,h); return 2; }
static int l_viewer_set_base_size(lua_State* L) { g_host->viewer_set_base_size((float)luaL_checknumber(L,1),(float)luaL_checknumber(L,2)); return 0; }
static int l_viewer_get_music_fullscreen(lua_State* L) { lua_pushboolean(L, g_host->viewer_get_music_fullscreen()); return 1; }
static int l_viewer_set_music_fullscreen(lua_State* L) { g_host->viewer_set_music_fullscreen(lua_toboolean(L,1)); return 0; }
static int l_viewer_get_is_music(lua_State* L) { lua_pushboolean(L, g_host->viewer_get_is_music()); return 1; }

// ---- Texture ----
static int l_get_texture_pixels(lua_State* L) {
    int w,h; const uint8_t* px = g_host->get_texture_pixels(&w,&h);
    if(!px||w<=0||h<=0){lua_pushnil(L);return 1;}
    lua_pushlstring(L,(const char*)px,(size_t)w*h*4); lua_pushinteger(L,w); lua_pushinteger(L,h); return 3;
}
static int l_get_original_pixels(lua_State* L) {
    int w,h; const uint8_t* px = g_host->get_original_pixels(&w,&h);
    if(!px||w<=0||h<=0){lua_pushnil(L);return 1;}
    lua_pushlstring(L,(const char*)px,(size_t)w*h*4); lua_pushinteger(L,w); lua_pushinteger(L,h); return 3;
}
static int l_upload_texture(lua_State* L) {
    size_t len; const char* data=luaL_checklstring(L,1,&len);
    int w=(int)luaL_checkinteger(L,2), h=(int)luaL_checkinteger(L,3);
    lua_pushinteger(L, g_host->upload_texture((const uint8_t*)data,w,h)); return 1;
}
static int l_free_texture(lua_State* L) { g_host->free_texture((unsigned int)luaL_checkinteger(L,1)); return 0; }

// ---- Display override ----
static int l_set_display_override(lua_State* L) {
    size_t len; const char* data=luaL_checklstring(L,1,&len);
    int w=(int)luaL_checkinteger(L,2), h=(int)luaL_checkinteger(L,3);
    lua_pushboolean(L, g_host->set_display_override((const uint8_t*)data,w,h)); return 1;
}
static int l_clear_display_override(lua_State* L) { g_host->clear_display_override(); return 0; }
static int l_is_display_overridden(lua_State* L) { lua_pushboolean(L, g_host->is_display_overridden()); return 1; }

// ---- Video ----
static int l_video_play(lua_State* L) { g_host->video_play(luaL_checkstring(L,1)); return 0; }
static int l_video_pause(lua_State* L) { g_host->video_pause(); return 0; }
static int l_video_resume(lua_State* L) { g_host->video_resume(); return 0; }
static int l_video_seek(lua_State* L) { g_host->video_seek(luaL_checknumber(L,1)); return 0; }
static int l_video_position(lua_State* L) { lua_pushnumber(L, g_host->video_position()); return 1; }
static int l_video_duration(lua_State* L) { lua_pushnumber(L, g_host->video_duration()); return 1; }
static int l_video_set_volume(lua_State* L) { g_host->video_set_volume((int)luaL_checkinteger(L,1)); return 0; }
static int l_video_set_speed(lua_State* L) { g_host->video_set_speed(luaL_checknumber(L,1)); return 0; }
static int l_video_get_speed(lua_State* L) { lua_pushnumber(L, g_host->video_get_speed()); return 1; }
static int l_video_set_loop(lua_State* L) { g_host->video_set_loop(lua_toboolean(L,1)); return 0; }
static int l_video_get_loop(lua_State* L) { lua_pushboolean(L, g_host->video_get_loop()); return 1; }
static int l_video_set_paused(lua_State* L) { g_host->video_set_paused(lua_toboolean(L,1)); return 0; }
static int l_video_is_paused(lua_State* L) { lua_pushboolean(L, g_host->video_is_paused()); return 1; }
static int l_video_frame_step(lua_State* L) { g_host->video_frame_step(lua_toboolean(L,1)); return 0; }
static int l_video_get_frame_size(lua_State* L) { int w,h; g_host->video_get_frame_size(&w,&h); lua_pushinteger(L,w); lua_pushinteger(L,h); return 2; }
static int l_video_tracks_json(lua_State* L) { const char* s=g_host->video_tracks_json(); if(s) lua_pushstring(L,s); else lua_pushnil(L); return 1; }

// ---- Physics ----
static int l_physics_set_enabled(lua_State* L) { g_host->physics_set_enabled(lua_toboolean(L,1)); return 0; }
static int l_physics_is_enabled(lua_State* L) { lua_pushboolean(L, g_host->physics_is_enabled()); return 1; }
static int l_physics_get_params(lua_State* L) { float g,m,d,s,k; g_host->physics_get_params(&g,&m,&d,&s,&k); lua_pushnumber(L,g); lua_pushnumber(L,m); lua_pushnumber(L,d); lua_pushnumber(L,s); lua_pushnumber(L,k); return 5; }
static int l_physics_set_params(lua_State* L) { g_host->physics_set_params((float)luaL_checknumber(L,1),(float)luaL_checknumber(L,2),(float)luaL_checknumber(L,3),(float)luaL_checknumber(L,4),(float)luaL_checknumber(L,5)); return 0; }
static int l_physics_poke(lua_State* L) { g_host->physics_poke((float)luaL_checknumber(L,1),(float)luaL_checknumber(L,2),(float)luaL_checknumber(L,3)); return 0; }
static int l_physics_reset(lua_State* L) { g_host->physics_reset(); return 0; }
static int l_physics_get_mesh_divisions(lua_State* L) { lua_pushinteger(L, g_host->physics_get_mesh_divisions()); return 1; }
static int l_physics_get_particle_count(lua_State* L) { lua_pushinteger(L, g_host->physics_get_particle_count()); return 1; }
static int l_physics_apply_force(lua_State* L) { g_host->physics_apply_force((int)luaL_checkinteger(L,1),(float)luaL_checknumber(L,2),(float)luaL_checknumber(L,3)); return 0; }
static int l_physics_apply_impulse(lua_State* L) { g_host->physics_apply_impulse((int)luaL_checkinteger(L,1),(float)luaL_checknumber(L,2),(float)luaL_checknumber(L,3)); return 0; }
static int l_physics_set_wind(lua_State* L) { g_host->physics_set_wind(lua_toboolean(L,1),(float)luaL_checknumber(L,2),(float)luaL_checknumber(L,3),(float)luaL_checknumber(L,4)); return 0; }
static int l_physics_max_displacement(lua_State* L) { lua_pushnumber(L, g_host->physics_max_displacement()); return 1; }
static int l_physics_get_positions(lua_State* L) {
    int n=g_host->physics_get_particle_count(); const float* pos=g_host->physics_get_positions();
    if(!pos||n<=0){lua_pushnil(L);return 1;}
    lua_pushlstring(L,(const char*)pos,(size_t)n*2*sizeof(float)); lua_pushinteger(L,n); return 2;
}
static int l_physics_get_velocities(lua_State* L) {
    int n=g_host->physics_get_particle_count(); const float* vel=g_host->physics_get_velocities();
    if(!vel||n<=0){lua_pushnil(L);return 1;}
    lua_pushlstring(L,(const char*)vel,(size_t)n*2*sizeof(float)); lua_pushinteger(L,n); return 2;
}

// ---- Softbody (legacy aliases) ----
static int l_softbody_poke(lua_State* L) { g_host->softbody_poke((float)luaL_checknumber(L,1),(float)luaL_checknumber(L,2),(float)luaL_checknumber(L,3)); return 0; }
static int l_softbody_reset(lua_State* L) { g_host->softbody_reset(); return 0; }
static int l_softbody_set_enabled(lua_State* L) { g_host->softbody_set_enabled(lua_toboolean(L,1)); return 0; }

// ---- UI ----
static int l_show_toast(lua_State* L) { g_host->ui_show_toast(luaL_checkstring(L,1)); return 0; }

// ---- Logging ----
static int l_log(lua_State* L) { const char* s=luaL_checkstring(L,1); if(g_host->log) g_host->log("[Lua] %s", s); return 0; }

// ---- Window ----
static int l_window_set_always_on_top(lua_State* L) { g_host->window_set_always_on_top(lua_toboolean(L,1)); return 0; }
static int l_window_set_opacity(lua_State* L) { g_host->window_set_opacity((float)luaL_checknumber(L,1)); return 0; }
static int l_window_invalidate(lua_State* L) { g_host->window_invalidate(); return 0; }

// ---- Plugin fullscreen UI flag (prevents mouse-exit-to-close) ----
static int l_set_fullscreen_ui(lua_State* L) {
    bool active = lua_toboolean(L, 1) != 0;
    if (g_host && g_host->config_set_bool)
        g_host->config_set_bool("__plugin_fullscreen_ui", active);
    return 0;
}

// ---- FBO ----
static int l_get_render_fbo(lua_State* L) { lua_pushinteger(L, g_host->get_render_fbo()); return 1; }
static int l_get_fbo_size(lua_State* L) { int w,h; g_host->get_fbo_size(&w,&h); lua_pushinteger(L,w); lua_pushinteger(L,h); return 2; }

// ---- File dialogs ----
static int l_file_save_dialog(lua_State* L) {
    const char* filter=luaL_checkstring(L,1), *def=luaL_checkstring(L,2);
    const char* r=g_host->file_save_dialog(filter,def); if(r) lua_pushstring(L,r); else lua_pushnil(L); return 1;
}
static int l_file_open_dialog(lua_State* L) {
    const char* filter=luaL_checkstring(L,1);
    const char* r=g_host->file_open_dialog(filter); if(r) lua_pushstring(L,r); else lua_pushnil(L); return 1;
}

// ---- File operations ----
static int l_get_current_file_path(lua_State* L) { const char* s=g_host->get_current_file_path(); if(s) lua_pushstring(L,s); else lua_pushnil(L); return 1; }
static int l_navigate_file(lua_State* L) { g_host->navigate_file((int)luaL_checkinteger(L,1)); return 0; }
static int l_navigate_to(lua_State* L) { g_host->navigate_to((int)luaL_checkinteger(L,1)); return 0; }
static int l_get_file_count(lua_State* L) { lua_pushinteger(L, g_host->get_file_count()); return 1; }
static int l_get_current_file_index(lua_State* L) { lua_pushinteger(L, g_host->get_current_file_index()); return 1; }
// v49 #2923: 查看器条目快照 JSON(多页格式已展开为 #pN 逐页条目) — 预览条数据源
static int l_get_viewer_entries(lua_State* L) { const char* s=g_host->get_viewer_entries(); if(s) lua_pushstring(L,s); else lua_pushnil(L); return 1; }

// ---- Clipboard ----
static int l_clipboard_copy_image(lua_State* L) {
    size_t len; const char* data=luaL_checklstring(L,1,&len);
    int w=(int)luaL_checkinteger(L,2), h=(int)luaL_checkinteger(L,3);
    lua_pushboolean(L, g_host->clipboard_copy_image((const uint8_t*)data,w,h)); return 1;
}
static int l_clipboard_copy_text(lua_State* L) { g_host->clipboard_copy_text(luaL_checkstring(L,1)); return 0; }
static int l_clipboard_copy_file(lua_State* L) { lua_pushboolean(L, g_host->clipboard_copy_file && g_host->clipboard_copy_file(luaL_checkstring(L,1))); return 1; }
static int l_clipboard_get_text(lua_State* L) { const char* s=g_host->clipboard_get_text(); if(s) lua_pushstring(L,s); else lua_pushnil(L); return 1; }

// ---- System info ----
static int l_get_fcc_version(lua_State* L) { const char* s=g_host->get_fcc_version(); if(s) lua_pushstring(L,s); else lua_pushnil(L); return 1; }
static int l_get_exe_dir(lua_State* L) { const char* s=g_host->get_exe_dir(); if(s) lua_pushstring(L,s); else lua_pushnil(L); return 1; }
static int l_get_config_dir(lua_State* L) { const char* s=g_host->get_config_dir(); if(s) lua_pushstring(L,s); else lua_pushnil(L); return 1; }

// ---- Command line ----
static int l_has_arg(lua_State* L) { lua_pushboolean(L, g_host->has_arg(luaL_checkstring(L,1))); return 1; }
static int l_get_arg_value(lua_State* L) { const char* s=g_host->get_arg_value(luaL_checkstring(L,1)); if(s) lua_pushstring(L,s); else lua_pushnil(L); return 1; }

// ---- Embedded resources ----
static int l_get_embedded_resource(lua_State* L) {
    const char* name=luaL_checkstring(L,1); int sz=0;
    const uint8_t* data=g_host->get_embedded_resource(name,&sz);
    if(!data||sz<=0){lua_pushnil(L);return 1;}
    lua_pushlstring(L,(const char*)data,(size_t)sz); return 1;
}

// ---- Music cover label persistence ----
static int l_get_music_cover_label(lua_State* L) {
    const char* musicPath=luaL_checkstring(L,1);
    char buf[512]; bool ok=g_host->get_music_cover_label(musicPath,buf,sizeof(buf));
    if(ok) lua_pushstring(L,buf); else lua_pushnil(L); return 1;
}
static int l_set_music_cover_label(lua_State* L) {
    g_host->set_music_cover_label(luaL_checkstring(L,1),luaL_checkstring(L,2)); return 0;
}

// ---- High-level UI drawing ----
static int l_ui_begin(lua_State* L) {
    const char* title=luaL_checkstring(L,1);
    float x=(float)luaL_optnumber(L,2,0), y=(float)luaL_optnumber(L,3,0);
    float w=(float)luaL_optnumber(L,4,0), h=(float)luaL_optnumber(L,5,0);
    int flags=(int)luaL_optinteger(L,6,0);
    lua_pushboolean(L, g_host->ui_begin(title,x,y,w,h,flags)); return 1;
}
static int l_ui_end(lua_State* L) { g_host->ui_end(); return 0; }
static int l_ui_text(lua_State* L) { g_host->ui_text(luaL_checkstring(L,1)); return 0; }
static int l_ui_text_colored(lua_State* L) {
    g_host->ui_text_colored((float)luaL_checknumber(L,1),(float)luaL_checknumber(L,2),(float)luaL_checknumber(L,3),(float)luaL_checknumber(L,4),luaL_checkstring(L,5)); return 0;
}
static int l_ui_push_font(lua_State* L) { if (g_host && g_host->ui_push_font) g_host->ui_push_font(); return 0; }
static int l_ui_pop_font(lua_State* L) { if (g_host && g_host->ui_pop_font) g_host->ui_pop_font(); return 0; }
static int l_ui_button(lua_State* L) { lua_pushboolean(L, g_host->ui_button(luaL_checkstring(L,1))); return 1; }
static int l_ui_separator(lua_State* L) { g_host->ui_separator(); return 0; }
static int l_ui_progress(lua_State* L) { g_host->ui_progress((float)luaL_checknumber(L,1)); return 0; }
static int l_ui_checkbox(lua_State* L) {
    bool v=lua_toboolean(L,2); bool changed=g_host->ui_checkbox(luaL_checkstring(L,1),&v);
    lua_pushboolean(L,v); lua_pushboolean(L,changed); return 2;
}
static int l_ui_slider_float(lua_State* L) {
    float v=(float)luaL_checknumber(L,2); bool changed=g_host->ui_slider_float(luaL_checkstring(L,1),&v,(float)luaL_checknumber(L,3),(float)luaL_checknumber(L,4));
    lua_pushnumber(L,v); lua_pushboolean(L,changed); return 2;
}
static int l_ui_slider_int(lua_State* L) {
    int v=(int)luaL_checkinteger(L,2); bool changed=g_host->ui_slider_int(luaL_checkstring(L,1),&v,(int)luaL_checkinteger(L,3),(int)luaL_checkinteger(L,4));
    lua_pushinteger(L,v); lua_pushboolean(L,changed); return 2;
}
static int l_ui_get_time(lua_State* L) { lua_pushnumber(L, g_host->ui_get_time()); return 1; }
static int l_ui_same_line(lua_State* L) { g_host->ui_same_line(); return 0; }
static int l_ui_image(lua_State* L) {
    unsigned int texId = (unsigned int)luaL_checkinteger(L, 1);
    float w = (float)luaL_checknumber(L, 2);
    float h = (float)luaL_checknumber(L, 3);
    if (g_host && g_host->ui_image) g_host->ui_image(texId, w, h);
    return 0;
}
static int l_ui_image_button(lua_State* L) {
    const char* label = luaL_checkstring(L, 1);
    unsigned int texId = (unsigned int)luaL_checkinteger(L, 2);
    float w = (float)luaL_checknumber(L, 3);
    float h = (float)luaL_checknumber(L, 4);
    if (g_host->ui_image_button) lua_pushboolean(L, g_host->ui_image_button(label, texId, w, h));
    else lua_pushboolean(L, false);
    return 1;
}
static int l_ui_get_window_pos(lua_State* L) { float x,y; g_host->ui_get_window_pos(&x,&y); lua_pushnumber(L,x); lua_pushnumber(L,y); return 2; }
static int l_ui_get_window_size(lua_State* L) { float w,h; g_host->ui_get_window_size(&w,&h); lua_pushnumber(L,w); lua_pushnumber(L,h); return 2; }
static int l_ui_set_window_pos(lua_State* L) { g_host->ui_set_window_pos((float)luaL_checknumber(L,1),(float)luaL_checknumber(L,2)); return 0; }
static int l_ui_is_window_hovered(lua_State* L) { lua_pushboolean(L, g_host->ui_is_window_hovered()); return 1; }
static int l_ui_get_content_region_avail(lua_State* L) { float w,h; g_host->ui_get_content_region_avail(&w,&h); lua_pushnumber(L,w); lua_pushnumber(L,h); return 2; }
static int l_ui_set_window_size(lua_State* L) { g_host->ui_set_window_size((float)luaL_checknumber(L,1),(float)luaL_checknumber(L,2)); return 0; }

// ---- Utility: upscale_nearest ----
static int l_upscale_nearest(lua_State* L) {
    size_t len; const char* data=luaL_checklstring(L,1,&len);
    int w=(int)luaL_checkinteger(L,2), h=(int)luaL_checkinteger(L,3);
    int nw=(int)luaL_checkinteger(L,4), nh=(int)luaL_checkinteger(L,5);
    if(w<=0||h<=0||nw<=0||nh<=0||len<(size_t)w*h*4){lua_pushnil(L);return 1;}
    const uint8_t* src=(const uint8_t*)data;
    std::string dst((size_t)nw*nh*4,'\0');
    uint8_t* d=(uint8_t*)dst.data();
    for(int y=0;y<nh;y++){int sy=(y*h)/nh;for(int x=0;x<nw;x++){int sx=(x*w)/nw;
        const uint8_t* s=src+(sy*w+sx)*4;uint8_t* p=d+(y*nw+x)*4;p[0]=s[0];p[1]=s[1];p[2]=s[2];p[3]=s[3];}}
    lua_pushlstring(L,dst.c_str(),dst.size()); return 1;
}
static int l_upscale_bilinear(lua_State* L) {
    size_t len; const char* data=luaL_checklstring(L,1,&len);
    int w=(int)luaL_checkinteger(L,2), h=(int)luaL_checkinteger(L,3);
    int nw=(int)luaL_checkinteger(L,4), nh=(int)luaL_checkinteger(L,5);
    if(w<=0||h<=0||nw<=0||nh<=0||len<(size_t)w*h*4){lua_pushnil(L);return 1;}
    const uint8_t* src=(const uint8_t*)data;
    std::string dst((size_t)nw*nh*4,'\0'); uint8_t* d=(uint8_t*)dst.data();
    for(int y=0;y<nh;y++){float fy=(float)y*(h-1)/(nh-1>0?nh-1:1);int y0=(int)fy,y1=y0+1<h?y0+1:y0;float wy=fy-y0;
        for(int x=0;x<nw;x++){float fx=(float)x*(w-1)/(nw-1>0?nw-1:1);int x0=(int)fx,x1=x0+1<w?x0+1:x0;float wx=fx-x0;
            for(int c=0;c<4;c++){float v=src[(y0*w+x0)*4+c]*(1-wx)*(1-wy)+src[(y0*w+x1)*4+c]*wx*(1-wy)+src[(y1*w+x0)*4+c]*(1-wx)*wy+src[(y1*w+x1)*4+c]*wx*wy;
                d[(y*nw+x)*4+c]=(uint8_t)(v+0.5f);}}}
    lua_pushlstring(L,dst.c_str(),dst.size()); return 1;
}
// ---- Events ----
// 注册者脚本来源(debug.getinfo caller): loadfile 块 source="@<路径>" 去'@'。
// 供 callbacks_drop 按包目录前缀卸载(扩展删除时清幽灵回调, #2059)。
static std::string cbCallerSrc(lua_State* L) {
    lua_Debug ar;
    if (lua_getstack(L, 1, &ar) && lua_getinfo(L, "S", &ar) && ar.source &&
        ar.source[0]) {
        std::string s = ar.source;
        if (s[0] == '@' || s[0] == '=') s.erase(0, 1);
        return s;
    }
    return {};
}
static int l_on_update(lua_State* L) { luaL_checktype(L,1,LUA_TFUNCTION); int r=luaL_ref(L,LUA_REGISTRYINDEX); std::string src=cbCallerSrc(L); {std::lock_guard<std::mutex> lk(g_callbackMutex); g_cbUpdates.push_back(r); g_cbUpdateSrcs.push_back(std::move(src));} return 0; }
static int l_on_render(lua_State* L) { luaL_checktype(L,1,LUA_TFUNCTION); int r=luaL_ref(L,LUA_REGISTRYINDEX); std::string src=cbCallerSrc(L); {std::lock_guard<std::mutex> lk(g_callbackMutex); g_cbRenderUI.push_back(r); g_cbRenderUISrcs.push_back(std::move(src));} return 0; }
static int l_on_image_loaded(lua_State* L) { luaL_checktype(L,1,LUA_TFUNCTION); int r=luaL_ref(L,LUA_REGISTRYINDEX); std::string src=cbCallerSrc(L); {std::lock_guard<std::mutex> lk(g_callbackMutex); g_cbImageLoaded.push_back(r); g_cbImageLoadedSrcs.push_back(std::move(src));} return 0; }
static int l_on_input(lua_State* L) { luaL_checktype(L,1,LUA_TFUNCTION); int r=luaL_ref(L,LUA_REGISTRYINDEX); std::string src=cbCallerSrc(L); {std::lock_guard<std::mutex> lk(g_callbackMutex); g_cbInputs.push_back(r); g_cbInputSrcs.push_back(std::move(src));} return 0; }

// 事件总线订阅按src前缀清理(l_callbacks_drop调用; g_evSubs定义在其后,
// 此处仅前向声明)
static size_t evDropSubsBySrc(lua_State* L, const char* prefix);

// fcc.callbacks_drop(dirPrefix) → 卸载数
// 按注册来源路径前缀卸载回调(扩展包目录删除/本地目录取消注册时, 由
// 热重载卸载流程调用, 清除幽灵 on_update/on_render/on_image_loaded/
// on_input 残留 — 否则被删脚本的回调永续触发)。
// renderUI 段需 g_luaRenderMutex(渲染线程同锁执行on_render) — 本函数通常
// 在worker任务上下文被调用(任务循环已持该锁), recursive_timed_mutex同线程
// 重入成功(旧timed_mutex恒失败→renderUI回调永不清理泄漏); renderDrawCallback
// 侧有stale-ref双检, unref与其调用互斥安全。
static int l_callbacks_drop(lua_State* L) {
    size_t n = 0;
    const char* prefix = luaL_checkstring(L, 1);
    size_t plen = strlen(prefix);
    auto matchSrc = [&](const std::string& s) {
        return s.size() >= plen && memcmp(s.data(), prefix, plen) == 0;
    };
    {
        // 段1: on_update/on_image_loaded/on_input — 仅callbackMutex
        std::lock_guard<std::mutex> lk(g_callbackMutex);
        size_t k = 0;
        for (size_t i = 0; i < g_cbUpdates.size(); i++) {
            if (matchSrc(g_cbUpdateSrcs[i])) {
                if (g_L) luaL_unref(g_L, LUA_REGISTRYINDEX, g_cbUpdates[i]);
                n++;
            } else {
                g_cbUpdates[k] = g_cbUpdates[i];
                g_cbUpdateSrcs[k] = g_cbUpdateSrcs[i];
                k++;
            }
        }
        g_cbUpdates.resize(k); g_cbUpdateSrcs.resize(k);
        k = 0;
        for (size_t i = 0; i < g_cbImageLoaded.size(); i++) {
            if (matchSrc(g_cbImageLoadedSrcs[i])) {
                if (g_L) luaL_unref(g_L, LUA_REGISTRYINDEX, g_cbImageLoaded[i]);
                n++;
            } else {
                g_cbImageLoaded[k] = g_cbImageLoaded[i];
                g_cbImageLoadedSrcs[k] = g_cbImageLoadedSrcs[i];
                k++;
            }
        }
        g_cbImageLoaded.resize(k); g_cbImageLoadedSrcs.resize(k);
        k = 0;
        for (size_t i = 0; i < g_cbInputs.size(); i++) {
            if (matchSrc(g_cbInputSrcs[i])) {
                if (g_L) luaL_unref(g_L, LUA_REGISTRYINDEX, g_cbInputs[i]);
                n++;
            } else {
                g_cbInputs[k] = g_cbInputs[i];
                g_cbInputSrcs[k] = g_cbInputSrcs[i];
                k++;
            }
        }
        g_cbInputs.resize(k); g_cbInputSrcs.resize(k);
    }
    // 段2: renderUI — 锁序与renderDrawCallback一致(renderMutex→callbackMutex,
    // 杜绝ABBA倒置); worker任务上下文经recursive锁重入成功
    {
        std::unique_lock<std::recursive_timed_mutex> rlk(g_luaRenderMutex,
                                               std::defer_lock);
        if (rlk.try_lock_for(std::chrono::milliseconds(50))) {
            std::lock_guard<std::mutex> lk(g_callbackMutex);
            size_t k2 = 0;
            for (size_t i = 0; i < g_cbRenderUI.size(); i++) {
                if (matchSrc(g_cbRenderUISrcs[i])) {
                    if (g_L)
                        luaL_unref(g_L, LUA_REGISTRYINDEX, g_cbRenderUI[i]);
                    n++;
                } else {
                    g_cbRenderUI[k2] = g_cbRenderUI[i];
                    g_cbRenderUISrcs[k2] = g_cbRenderUISrcs[i];
                    k2++;
                }
            }
            g_cbRenderUI.resize(k2); g_cbRenderUISrcs.resize(k2);
        } else if (!g_cbRenderUI.empty()) {
            luaLog("[Lua] callbacks_drop: render锁繁忙, on_render回调本轮未清"
                   "(下次卸载补清)");
        }
    }
    // 事件总线订阅清理(见前向声明)
    n += evDropSubsBySrc(L, prefix);
    lua_pushinteger(L, (lua_Integer)n);
    return 1;
}

// ============================================================================
// 事件总线 — 高性能事件注册/分发
//
// 类型: tick(每帧) / timer(定时间隔) / key(键盘, 可捕获) / mouse(移动/按键/
//       滚轮, 移动合并) / ui(菜单) / particle(粒子状态变化) / physics(物理
//       冲量) / anim(动画曲线事件) / 自定义(任意名字, emit同步分发)
//
// 线程模型:
//   - 主线程: busInputCallback 快速入队(原子位图O(1)消费判定, 零Lua调用)
//   - worker: 独占订阅表+分发(所有 fcc.events.* 都在worker执行)
//   - 自定义事件: emit与订阅同线程 → 同步直发(payload零序列化)
// ============================================================================

enum LuaEvType {
    EV_KEY_DOWN = 0, EV_KEY_UP, EV_MOUSE_MOVE, EV_MOUSE_DOWN, EV_MOUSE_UP,
    EV_WHEEL, EV_UI, EV_PARTICLE, EV_PHYSICS, EV_ANIM,
    EV_TICK, EV_TIMER, EV_CUSTOM,
    EV_FRAME_SLOW,   // (#13768风主令) 帧率事件: 帧时长>thresholdMs 触发
    EV_TYPE_COUNT
};

struct BusEvent {
    int type = 0;
    int key = 0;    // key码/按钮/滚轮delta/种类码
    int x = 0, y = 0;
    int mods = 0;
    std::string str;    // ui标签(仅EV_UI)
};

struct EvSub {
    int id = 0;
    int ref = 0;                    // Lua handler registry ref
    LuaEvType type = EV_TICK;
    // key 过滤
    uint64_t keyBits[8] = {};       // ≤512 glfw键位图
    bool capture = false;
    // mouse 过滤
    bool mouseMove = false;
    bool wheel = false;
    uint32_t buttonBits = 0;        // bit0=L bit1=M bit2=R
    // capture作用矩形(#10830): 屏幕像素矩形{x,y,w,h}; 仅rect内的鼠标
    // down/move/wheel 事件匹配该订阅且被消费(棋盘矩形内禁用宿主拖图);
    // up事件不按rect过滤(状态跟踪不丢失)。false=无矩形(全屏, 旧行为)。
    bool hasRect = false;
    float rectX = 0, rectY = 0, rectW = 0, rectH = 0;
    // tick 限频
    double minInterval = 0.0;
    double lastFire = 0.0;
    double prevFire = 0.0;          // dt=lastFire-prevFire
    bool hasFired = false;
    // timer
    double interval = 0.0;
    double nextFire = 0.0;
    long fireCount = 0;             // 0=无限
    long fired = 0;
    // (#13768) frame_slow: 触发阈值 ms (默认3)
    double thresholdMs = 3.0;
    // 自定义事件名(空=通配全部自定义事件)
    std::string name;
    std::string src;                // 注册脚本源(callbacks_drop清场)
};

static std::vector<EvSub> g_evSubs;             // worker独占
static int g_evNextId = 1;
// 主线程快速判定原子镜像(worker订阅表变更时重算)
static std::atomic<uint64_t> g_keyInterest[8];      // 键订阅位图
static std::atomic<uint64_t> g_keyCaptureBits[8];   // 键捕获位图(消费keybind)
static std::atomic<uint32_t> g_mouseCapButtons{0};  // 鼠标键捕获位图(消费)
static std::atomic<uint32_t> g_wheelCap{0};         // 滚轮捕获(消费)
// #10830: 上两个原子量仅统计**无rect**的capture订阅(全局消费); 带rect的
// capture订阅消费判定需位置 → 快照(互斥锁保护, worker订阅变更时重建,
// 主线程busInputCallback只读遍历 — 订阅变更罕见, 锁无竞争)。
struct EvCapRect { uint32_t buttons; bool wheel; float x, y, w, h; };
static std::mutex g_capRectMx;
static std::vector<EvCapRect> g_capRects;
static std::atomic<bool> g_anyKeySub{false};
static std::atomic<bool> g_anyMouseSub{false};
static std::atomic<bool> g_anyTickSub{false};
static std::atomic<uint32_t> g_typeSubMask{0};      // bit=LuaEvType有订阅
static std::atomic<double> g_nextTimerDeadline{0.0};// 0=无timer(worker写)
// (#13768) frame_slow最小阈值(μs, worker订阅变更时重算; 主线程O(1)门槛)
static std::atomic<double> g_frameSlowMinUs{0.0};

// 事件队列(主线程→worker)
static std::mutex g_evQueueMx;
static std::deque<BusEvent> g_evQueue;
// 鼠标移动合并(只保留最新)
static std::mutex g_mouseMx;
static int g_mouseMoveX = 0, g_mouseMoveY = 0;
static bool g_mouseMoveDirty = false;
// tick信号(主线程每帧)
static std::atomic<bool> g_needTick{false};
static double g_pendingTickTime = 0.0;

static inline bool testKeyBit(std::atomic<uint64_t>* arr, int key) {
    if (key < 0 || key >= 512) return false;
    return (arr[key >> 6].load(std::memory_order_relaxed) >> (key & 63)) & 1ULL;
}

static void evPush(BusEvent&& e) {
    std::lock_guard<std::mutex> lk(g_evQueueMx);
    if (g_evQueue.size() >= 4096) return;   // 防worker停滞无限堆积
    g_evQueue.push_back(std::move(e));
    g_taskQueueCV.notify_one();
}

// ---- GLFW 键名表(双向) ----
struct KeyNameEntry { const char* name; int code; };
static const KeyNameEntry kKeyNames[] = {
    {"space",32},{"apostrophe",39},{"comma",44},{"minus",45},{"period",46},
    {"slash",47},{"0",48},{"1",49},{"2",50},{"3",51},{"4",52},{"5",53},{"6",54},
    {"7",55},{"8",56},{"9",57},{"semicolon",59},{"equal",61},
    {"a",65},{"b",66},{"c",67},{"d",68},{"e",69},{"f",70},{"g",71},{"h",72},
    {"i",73},{"j",74},{"k",75},{"l",76},{"m",77},{"n",78},{"o",79},{"p",80},
    {"q",81},{"r",82},{"s",83},{"t",84},{"u",85},{"v",86},{"w",87},{"x",88},
    {"y",89},{"z",90},{"left_bracket",91},{"backslash",92},{"right_bracket",93},
    {"grave_accent",96},{"escape",256},{"enter",257},{"tab",258},
    {"backspace",259},{"insert",260},{"delete",261},{"right",262},{"left",263},
    {"down",264},{"up",265},{"page_up",266},{"page_down",267},{"home",268},
    {"end",269},{"caps_lock",280},{"scroll_lock",281},{"num_lock",282},
    {"print_screen",283},{"pause",284},
    {"f1",290},{"f2",291},{"f3",292},{"f4",293},{"f5",294},{"f6",295},
    {"f7",296},{"f8",297},{"f9",298},{"f10",299},{"f11",300},{"f12",301},
    {"kp_0",320},{"kp_1",321},{"kp_2",322},{"kp_3",323},{"kp_4",324},
    {"kp_5",325},{"kp_6",326},{"kp_7",327},{"kp_8",328},{"kp_9",329},
    {"kp_decimal",330},{"kp_divide",331},{"kp_multiply",332},
    {"kp_subtract",333},{"kp_add",334},{"kp_enter",335},{"kp_equal",336},
    {"left_shift",340},{"left_ctrl",341},{"left_alt",342},{"left_super",343},
    {"right_shift",344},{"right_ctrl",345},{"right_alt",346},{"right_super",347},
    {"menu",348},
};
static int keyNameToCode(const char* name) {
    for (auto& e : kKeyNames)
        if (strcmp(e.name, name) == 0) return e.code;
    return -1;
}
static const char* keyCodeToName(int code) {
    for (auto& e : kKeyNames)
        if (e.code == code) return e.name;
    return nullptr;
}

// ---- 订阅表原子镜像重算(worker, 订阅变更后) ----
static void evRecomputeAtomics(double nowSec) {
    uint64_t interest[8] = {}, capture[8] = {};
    uint32_t mouseCap = 0;
    bool wheelCap = false;
    bool anyKey = false, anyMouse = false, anyTick = false;
    uint32_t mask = 0;
    double nextTimer = 0.0;
    double frameSlowMinUs = 1e30;   // (#13768) 订阅阈值最小值
    std::vector<EvCapRect> capRects;   // #10830: 带rect的capture订阅快照
    // interest=全部订阅并集(事件入队判定); capture=独占订阅并集
    // (消费宿主输入; 独占分发者由evExclusiveSubId逆序取最后注册的命中者)
    // #10830: 无rect的capture→全局原子位图(旧路径); 带rect的→capRects快照
    // (消费判定需事件位置)。
    for (auto& s : g_evSubs) {
        mask |= (1u << (int)s.type);
        switch (s.type) {
        case EV_KEY_DOWN:
            anyKey = true;
            for (int w = 0; w < 8; w++) {
                interest[w] |= s.keyBits[w];
                if (s.capture) capture[w] |= s.keyBits[w];
            }
            break;
        case EV_MOUSE_DOWN: case EV_MOUSE_MOVE:
        case EV_MOUSE_UP: case EV_WHEEL:
            anyMouse = true;
            if (s.capture) {
                if (s.hasRect) {
                    capRects.push_back({s.buttonBits, s.wheel,
                                        s.rectX, s.rectY, s.rectW, s.rectH});
                } else {
                    mouseCap |= s.buttonBits;
                    wheelCap = wheelCap || s.wheel;
                }
            }
            break;
        case EV_TICK: case EV_TIMER:
            anyTick = true;
            if (s.type == EV_TIMER &&
                (nextTimer == 0.0 || s.nextFire < nextTimer))
                nextTimer = s.nextFire;
            break;
        case EV_FRAME_SLOW:
            if (s.thresholdMs * 1000.0 < frameSlowMinUs)
                frameSlowMinUs = s.thresholdMs * 1000.0;
            break;
        default: break;
        }
    }
    for (int w = 0; w < 8; w++) {
        g_keyInterest[w].store(interest[w], std::memory_order_relaxed);
        g_keyCaptureBits[w].store(capture[w], std::memory_order_relaxed);
    }
    g_anyKeySub.store(anyKey, std::memory_order_relaxed);
    g_anyMouseSub.store(anyMouse, std::memory_order_relaxed);
    g_anyTickSub.store(anyTick, std::memory_order_relaxed);
    g_typeSubMask.store(mask, std::memory_order_relaxed);
    g_nextTimerDeadline.store(nextTimer, std::memory_order_relaxed);
    g_frameSlowMinUs.store(frameSlowMinUs, std::memory_order_relaxed);
    // #2104修复: 鼠标键/滚轮消费位图必须随订阅重算落盘 — 此前只算不存,
    // g_mouseCapButtons恒0 → busInputCallback的case3/4永远返回false,
    // capture订阅"分发正常但消费失效" → 宿主不再按捕获位处理该输入
    g_mouseCapButtons.store(mouseCap, std::memory_order_relaxed);
    g_wheelCap.store(wheelCap ? 1u : 0u, std::memory_order_relaxed);
    {   // #10830: rect快照换入(写者=worker且唯一, 读者=主线程只读)
        std::lock_guard<std::mutex> lk(g_capRectMx);
        g_capRects = std::move(capRects);
    }
    (void)nowSec;
}

static double evNowSec() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// #10830: 鼠标键在屏幕(x,y)处按下/滚轮是否被capture订阅消费 —
// 无rect的capture=全局原子位图(旧行为); 带rect的=事件位置命中矩形才消费。
// 主线程busInputCallback调用, 只读遍历rect快照(互斥锁, 订阅变更罕见无竞争)。
static bool evMouseCapConsumedAt(int button, int x, int y, bool wheel) {
    if (!wheel) {
        if ((g_mouseCapButtons.load(std::memory_order_relaxed)
             >> (button & 31)) & 1u)
            return true;
    } else if (g_wheelCap.load(std::memory_order_relaxed) != 0) {
        return true;
    }
    std::lock_guard<std::mutex> lk(g_capRectMx);
    for (auto& r : g_capRects) {
        if (wheel ? !r.wheel
                  : (((r.buttons >> (button & 31)) & 1u) == 0))
            continue;
        if ((float)x >= r.x && (float)x < r.x + r.w &&
            (float)y >= r.y && (float)y < r.y + r.h)
            return true;
    }
    return false;
}

// ---- 主线程输入回调(宿主input_register契约: 0=key_down 1=key_up
//      2=move 3=down 4=up 5=wheel; 返回true=消费) ----
static bool busInputCallback(int event_type, int key, int x, int y,
                             int modifiers, void* /*userdata*/) {
    if (!g_luaReady || g_shuttingDown.load()) return false;
    int busType = -1;
    switch (event_type) {
    case 0: {
        bool interested = testKeyBit(g_keyInterest, key);
        if (interested)
            evPush({EV_KEY_DOWN, key, x, y, modifiers, {}});
        return interested && testKeyBit(g_keyCaptureBits, key);
    }
    case 1:
        if (testKeyBit(g_keyInterest, key))
            evPush({EV_KEY_UP, key, x, y, modifiers, {}});
        return false;
    case 2:
        if (!g_anyMouseSub.load(std::memory_order_relaxed)) return false;
        {
            std::lock_guard<std::mutex> lk(g_mouseMx);
            g_mouseMoveX = x; g_mouseMoveY = y; g_mouseMoveDirty = true;
        }
        return false;
    case 3: case 4:
        if (!g_anyMouseSub.load(std::memory_order_relaxed)) return false;
        evPush({event_type == 3 ? EV_MOUSE_DOWN : EV_MOUSE_UP,
                key, x, y, modifiers, {}});
        // capture订阅的鼠标键=消费(宿主鼠标交互不再触发);
        // #10830: 带rect的capture仅事件位置在矩形内才消费(位置相关)
        return evMouseCapConsumedAt(key, x, y, false);
    case 5:
        if (!g_anyMouseSub.load(std::memory_order_relaxed)) return false;
        evPush({EV_WHEEL, key, x, y, modifiers, {}});
        return evMouseCapConsumedAt(0, x, y, true);
    case 100:
        // 捕获键查询(无副作用): 宿主keybind长按repeat循环用
        return testKeyBit(g_keyCaptureBits, key);
    case 101:
        // #10830: 鼠标键位置捕获查询(无副作用): key=button, (x,y)=屏幕坐标
        // → 该位置的按下是否会被capture消费。宿主拖拽启动/冻结豁免用。
        return evMouseCapConsumedAt(key, x, y, false);
    case 7:   // 主exe粒子状态事件(broadcastInputEvent高类型号)
        busType = EV_PARTICLE; break;
    case 8:   // 物理冲量事件
        busType = EV_PHYSICS; break;
    case 9:   // 动画曲线事件
        busType = EV_ANIM; break;
    case 10:
        // (#13768) 帧率事件: x=frameMs(μs), y=gpuTotalMs(μs), key=trailOn,
        // mods=云轨迹stamp数 — 订阅阈值最小值门槛(O(1)), 各订阅阈值分发再过滤
        if ((double)x < g_frameSlowMinUs.load(std::memory_order_relaxed))
            return false;
        busType = EV_FRAME_SLOW; break;
    default:
        return false;
    }
    // 数值事件类型: 有订阅才入队(g_typeSubMask快速门槛)
    uint32_t mask = g_typeSubMask.load(std::memory_order_relaxed);
    if (mask & (1u << busType)) {
        evPush({busType, key, x, y, modifiers, {}});
        g_taskQueueCV.notify_one();
    }
    return false;
}

// 订阅s是否命中事件e(分发/独占判定共用)
static bool evSubMatchEvent(const EvSub& s, const BusEvent& e) {
    switch (s.type) {
    case EV_KEY_DOWN:
        return (e.type == EV_KEY_DOWN || e.type == EV_KEY_UP) &&
               (e.key >= 0 && e.key < 512 &&
                ((s.keyBits[e.key >> 6] >> (e.key & 63)) & 1ULL));
    case EV_MOUSE_MOVE:
        if (e.type == EV_MOUSE_MOVE) return s.mouseMove;
        if (e.type == EV_MOUSE_DOWN || e.type == EV_MOUSE_UP)
            return ((s.buttonBits >> (e.key & 3)) & 1u) != 0;
        if (e.type == EV_WHEEL) return s.wheel;
        return false;
    case EV_UI:
    case EV_PARTICLE:
    case EV_PHYSICS:
    case EV_ANIM:
        return e.type == s.type;
    default:
        return e.type == s.type;
    }
}

// #10830: rect订阅的分发位置过滤 — EV_MOUSE_UP不按rect过滤(按下者必收
// 释放事件, 状态跟踪不丢失); move/down/wheel仅事件位置在矩形内分发;
// 非鼠标事件(键盘/UI等)与无rect订阅不过滤。
static bool evRectDeliver(const EvSub& s, const BusEvent& e) {
    if (!s.hasRect) return true;
    if (e.type == EV_MOUSE_UP) return true;
    if (e.type != EV_MOUSE_MOVE && e.type != EV_MOUSE_DOWN &&
        e.type != EV_WHEEL)
        return true;
    return (float)e.x >= s.rectX && (float)e.x < s.rectX + s.rectW &&
           (float)e.y >= s.rectY && (float)e.y < s.rectY + s.rectH;
}

// #10830: rect订阅的独占声明权 — EV_MOUSE_UP不得独占(释放事件广播给全部
// 命中订阅者, 其他订阅者的按下状态跟踪不受rect订阅影响);
// down/move/wheel仅矩形内可独占。
static bool evRectCanClaim(const EvSub& s, const BusEvent& e) {
    if (!s.hasRect) return true;
    if (e.type == EV_MOUSE_UP) return false;
    return evRectDeliver(s, e);
}

// 独占处理权: 最后注册且命中过滤的capture订阅者id; -1=无独占(广播)
// (后注册覆盖先注册; 非独占者不收事件也不消费宿主输入)
static int evExclusiveSubId(const BusEvent& e) {
    for (auto it = g_evSubs.rbegin(); it != g_evSubs.rend(); ++it) {
        if (it->capture && evSubMatchEvent(*it, e) &&
            evRectCanClaim(*it, e)) return it->id;
    }
    return -1;
}

// ---- worker分发 ----
// 安全调用: 栈顶nargs个参数(参数在handler之下), pcall
static bool evDispatch(lua_State* L, const EvSub& s, int nargs) {
    int base = lua_gettop(L) - nargs;   // 首参数位置(1基)
    lua_rawgeti(L, LUA_REGISTRYINDEX, s.ref);
    lua_insert(L, base + 1);            // handler插到参数前
    if (lua_pcall(L, nargs, 0, 0) != LUA_OK) {
        const char* err = lua_tostring(L, -1);
        luaLog("[Lua] events handler(id=%d type=%d) error: %s",
               s.id, (int)s.type, err ? err : "(unknown)");
        lua_pop(L, 1);
        return false;
    }
    return true;
}

// 按id查找订阅(handler分发两阶段: 已off自动跳过)
static EvSub* evFindSub(int id) {
    for (auto& s : g_evSubs)
        if (s.id == id) return &s;
    return nullptr;
}

static void pumpEventBus(lua_State* L) {
    if (!L) return;
    double now = evNowSec();
    std::vector<BusEvent> evs;
    {
        std::lock_guard<std::mutex> lk(g_evQueueMx);
        evs.reserve(g_evQueue.size());
        while (!g_evQueue.empty()) {
            evs.push_back(std::move(g_evQueue.front()));
            g_evQueue.pop_front();
        }
    }
    // 2. 鼠标移动合并事件
    BusEvent moveEvt;
    bool hasMove = false;
    {
        std::lock_guard<std::mutex> lk(g_mouseMx);
        if (g_mouseMoveDirty) {
            moveEvt = {EV_MOUSE_MOVE, 0, g_mouseMoveX, g_mouseMoveY, 0, {}};
            g_mouseMoveDirty = false;
            hasMove = true;
        }
    }
    if (hasMove) evs.push_back(std::move(moveEvt));

    // 3. 分发队列事件 — 两阶段(handler内可再on/off订阅, 先收集id再按id
    //    查找分发, 已off的自动跳过, 无迭代器失效)
    for (auto& e : evs) {
        int matched[64];
        int nMatched = 0;
        int capSubId = evExclusiveSubId(e);   // 独占者过滤
        for (auto& s : g_evSubs) {
            if (nMatched >= 64) break;
            if (capSubId >= 0 && s.id != capSubId) continue;
            if (evSubMatchEvent(s, e) && evRectDeliver(s, e))
                matched[nMatched++] = s.id;
        }
        for (int mi = 0; mi < nMatched; mi++) {
            EvSub* s = evFindSub(matched[mi]);
            if (!s) continue;
            int top = lua_gettop(L);
            switch (e.type) {
            case EV_KEY_DOWN: case EV_KEY_UP: {
                const char* kn = keyCodeToName(e.key);
                char fallback[32];
                if (!kn) { snprintf(fallback, sizeof(fallback), "key_%d", e.key); kn = fallback; }
                lua_pushstring(L, kn);
                lua_pushinteger(L, e.mods);
                lua_pushboolean(L, e.type == EV_KEY_DOWN);
                evDispatch(L, *s, 3);
                break;
            }
            case EV_MOUSE_MOVE: case EV_MOUSE_DOWN: case EV_MOUSE_UP: {
                const char* kind = (e.type == EV_MOUSE_MOVE) ? "move"
                                 : (e.type == EV_MOUSE_DOWN) ? "down" : "up";
                lua_pushstring(L, kind);
                lua_pushinteger(L, e.x);
                lua_pushinteger(L, e.y);
                lua_pushinteger(L, e.key);
                lua_pushinteger(L, e.mods);
                evDispatch(L, *s, 5);
                break;
            }
            case EV_WHEEL:
                lua_pushstring(L, "wheel");
                lua_pushinteger(L, e.x);
                lua_pushinteger(L, e.y);
                lua_pushinteger(L, e.key);
                lua_pushinteger(L, e.mods);
                evDispatch(L, *s, 5);
                break;
            case EV_UI:
                lua_pushstring(L, "menu");
                lua_pushstring(L, e.str.c_str());
                evDispatch(L, *s, 2);
                break;
            case EV_FRAME_SLOW:
                // (#13768) 各订阅阈值过滤: handler(trailOn, frameMsUs, gpuUs, stampN)
                if ((double)e.x < s->thresholdMs * 1000.0) break;
                lua_pushinteger(L, e.key);
                lua_pushinteger(L, e.x);
                lua_pushinteger(L, e.y);
                lua_pushinteger(L, e.mods);
                evDispatch(L, *s, 4);
                break;
            default:
                lua_pushinteger(L, e.key);
                lua_pushinteger(L, e.x);
                lua_pushinteger(L, e.y);
                lua_pushinteger(L, e.mods);
                evDispatch(L, *s, 4);
                break;
            }
            lua_settop(L, top);
        }
        // 旧on_input回调(修复死代码: 原注册从未分发) — 快照refs防重入增删
        if (!g_cbInputs.empty()) {
            std::vector<int> cbs;
            {std::lock_guard<std::mutex> lk(g_callbackMutex); cbs = g_cbInputs;}
            for (int ref : cbs) {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
                lua_pushinteger(L, e.type);
                lua_pushinteger(L, e.key);
                lua_pushinteger(L, e.x);
                lua_pushinteger(L, e.y);
                lua_pushinteger(L, e.mods);
                if (lua_pcall(L, 5, 0, 0) != LUA_OK) {
                    const char* err = lua_tostring(L, -1);
                    luaLog("[Lua] on_input error: %s", err ? err : "(unknown)");
                    lua_pop(L, 1);
                }
                lua_settop(L, top);
            }
        }
    }

    // 4. tick(每帧, 订阅者各自限频) — 两阶段同上
    if (g_needTick.exchange(false)) {
        double t = g_pendingTickTime;
        struct DueTick { int id; double t, dt; };
        DueTick due[64];
        int nDue = 0;
        int tickCap = -1;   // 独占tick: 最后注册的capture订阅
        for (auto it = g_evSubs.rbegin(); it != g_evSubs.rend(); ++it) {
            if (it->type == EV_TICK && it->capture) { tickCap = it->id; break; }
        }
        for (auto& s : g_evSubs) {
            if (s.type != EV_TICK || nDue >= 64) continue;
            if (tickCap >= 0 && s.id != tickCap) continue;
            if (s.minInterval > 0.0 && s.hasFired &&
                t - s.lastFire < s.minInterval)
                continue;
            double prev = s.hasFired ? s.lastFire : t - (1.0 / 60.0);
            s.prevFire = prev;
            s.lastFire = t;
            s.hasFired = true;
            due[nDue].id = s.id;
            due[nDue].t = t;
            due[nDue].dt = t - prev;
            nDue++;
        }
        for (int i = 0; i < nDue; i++) {
            EvSub* s = evFindSub(due[i].id);
            if (!s) continue;
            int top = lua_gettop(L);
            lua_pushnumber(L, due[i].t);
            lua_pushnumber(L, due[i].dt);
            evDispatch(L, *s, 2);
            lua_settop(L, top);
        }
    }

    // 5. timers — 两阶段: 先算到期列表(状态推进), 再逐个分发
    {
        int deadIds[64];
        int nDead = 0;
        struct DueTimer { int id; double t; long n; };
        DueTimer dueT[64];
        int nDueT = 0;
        int timerCap = -1;  // 独占timer: 最后注册的capture订阅
        for (auto it = g_evSubs.rbegin(); it != g_evSubs.rend(); ++it) {
            if (it->type == EV_TIMER && it->capture) { timerCap = it->id; break; }
        }
        for (auto& s : g_evSubs) {
            if (s.type != EV_TIMER) continue;
            if (timerCap >= 0 && s.id != timerCap) continue;
            while (now >= s.nextFire) {
                s.fired++;
                double nf = s.nextFire + s.interval;
                s.nextFire = (nf > now) ? nf : now + s.interval;  // 滞后跳齐
                if (nDueT < 64) {
                    dueT[nDueT].id = s.id;
                    dueT[nDueT].t = now;
                    dueT[nDueT].n = s.fired;
                    nDueT++;
                }
                if (s.fireCount > 0 && s.fired >= s.fireCount) {
                    if (nDead < 64) deadIds[nDead++] = s.id;
                    break;
                }
            }
        }
        for (int i = 0; i < nDueT; i++) {
            EvSub* s = evFindSub(dueT[i].id);
            if (!s) continue;
            int top = lua_gettop(L);
            lua_pushnumber(L, dueT[i].t);
            lua_pushinteger(L, dueT[i].n);
            evDispatch(L, *s, 2);
            lua_settop(L, top);
        }
        if (nDead > 0) {
            for (int i = 0; i < nDead; i++) {
                for (auto it = g_evSubs.begin(); it != g_evSubs.end(); ++it)
                    if (it->id == deadIds[i]) {
                        luaL_unref(L, LUA_REGISTRYINDEX, it->ref);
                        g_evSubs.erase(it);
                        break;
                    }
            }
            evRecomputeAtomics(now);
        }
    }
}


// ---- fcc.events.* Lua API (全部worker线程执行 → 订阅表无锁) ----

// 内建类型名解析; 非内建名=自定义事件
static bool evResolveType(const char* t, LuaEvType& out) {
    if (!strcmp(t, "tick")) { out = EV_TICK; return true; }
    if (!strcmp(t, "timer")) { out = EV_TIMER; return true; }
    if (!strcmp(t, "frame_slow")) { out = EV_FRAME_SLOW; return true; }
    if (!strcmp(t, "key")) { out = EV_KEY_DOWN; return true; }
    if (!strcmp(t, "mouse")) { out = EV_MOUSE_MOVE; return true; }
    if (!strcmp(t, "ui")) { out = EV_UI; return true; }
    if (!strcmp(t, "particle")) { out = EV_PARTICLE; return true; }
    if (!strcmp(t, "physics")) { out = EV_PHYSICS; return true; }
    if (!strcmp(t, "anim")) { out = EV_ANIM; return true; }
    if (!strcmp(t, "custom")) { out = EV_CUSTOM; return true; }
    return false;
}

// on(type, handler, opts?) → subId
//   type: 内建名(tick/timer/key/mouse/ui/particle/physics/anim)或
//         任意自定义事件名(emit分发); "custom"=全部自定义事件通配
//   opts: capture=true(独占处理权 — 最后注册的独占者独占该事件:
//         其余订阅者不收事件, key/mouse/wheel同时消费宿主输入)
//         key={keys={"up",...}} mouse={move=true, buttons={0,1,2}, wheel=true}
//         rect={x,y,w,h}(#10830: capture作用矩形, 屏幕像素 — 仅rect内的
//         鼠标down/move/wheel匹配且消费; up不按rect过滤防状态跟踪丢失)
//         tick={hz=N}
//         timer={interval=S, count=N}
//         自定义={name=...}(on("custom",fn,{name="x"})等价on("x",fn))
//   键盘全键状态变化: on("key",h)收全部键down+up → h(keyName,mods,isDown)
//   鼠标全键状态变化: on("mouse",h,{buttons={0,1,2}})收全部键down+up →
//         h("down"/"up",x,y,button,mods); 单键电平查询: fcc.key_down/key名
//         或数字码, fcc.mouse_down(0=L,1=M,2=R)
static int l_events_on(lua_State* L) {
    const char* t = luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    EvSub s;
    s.src = cbCallerSrc(L);
    LuaEvType builtin;
    if (evResolveType(t, builtin)) {
        s.type = builtin;
    } else {
        s.type = EV_CUSTOM;
        s.name = t;
    }
    if (lua_istable(L, 3)) {
        // key过滤
        lua_getfield(L, 3, "keys");
        if (lua_istable(L, -1)) {
            int n = (int)lua_objlen(L, -1);
            for (int i = 1; i <= n; i++) {
                lua_rawgeti(L, -1, i);
                if (lua_isstring(L, -1)) {
                    const char* kn = lua_tostring(L, -1);
                    int code = keyNameToCode(kn);
                    if (code >= 0 && code < 512)
                        s.keyBits[code >> 6] |= (1ULL << (code & 63));
                    else
                        luaLog("[Lua] events.on: 未知键名 '%s' (忽略)", kn);
                } else if (lua_isnumber(L, -1)) {
                    int code = (int)lua_tointeger(L, -1);
                    if (code >= 0 && code < 512)
                        s.keyBits[code >> 6] |= (1ULL << (code & 63));
                }
                lua_pop(L, 1);
            }
            // 未列键=订阅全部(全键关注, 捕获仍只对所列键生效)
            bool any = false;
            for (int w = 0; w < 8; w++) any = any || s.keyBits[w];
            if (!any)
                for (int w = 0; w < 8; w++) s.keyBits[w] = ~0ULL;
        }
        lua_pop(L, 1);
        lua_getfield(L, 3, "capture");
        if (lua_toboolean(L, -1)) s.capture = true;
        lua_pop(L, 1);
        // mouse过滤
        lua_getfield(L, 3, "move");
        if (lua_toboolean(L, -1)) s.mouseMove = true;
        lua_pop(L, 1);
        lua_getfield(L, 3, "wheel");
        if (lua_toboolean(L, -1)) s.wheel = true;
        lua_pop(L, 1);
        lua_getfield(L, 3, "buttons");
        if (lua_istable(L, -1)) {
            int n = (int)lua_objlen(L, -1);
            for (int i = 1; i <= n && i <= 8; i++) {
                lua_rawgeti(L, -1, i);
                int b = (int)lua_tointeger(L, -1);
                if (b >= 0 && b < 3) s.buttonBits |= (1u << b);
                lua_pop(L, 1);
            }
        } else {
            s.buttonBits = 0x7;   // 缺省=全键
        }
        lua_pop(L, 1);
        // #10830: capture作用矩形 rect={x,y,w,h}(屏幕像素) — 仅rect内的
        // 鼠标down/move/wheel匹配该订阅且消费宿主输入(up不过滤防状态丢失)。
        // 典型: 游戏棋盘矩形内禁用宿主左键拖图。缺省=无矩形(全屏, 旧行为)。
        // 仅鼠标类订阅有效; w/h须>0, 非法值忽略(视为无矩形)。
        lua_getfield(L, 3, "rect");
        if (lua_istable(L, -1)) {
            float rx = 0, ry = 0, rw = 0, rh = 0;
            lua_getfield(L, -1, "x");  rx = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            lua_getfield(L, -1, "y");  ry = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            lua_getfield(L, -1, "w");  rw = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            lua_getfield(L, -1, "h");  rh = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            if (rw > 0 && rh > 0) {
                s.hasRect = true;
                s.rectX = rx; s.rectY = ry; s.rectW = rw; s.rectH = rh;
            } else {
                luaLog("[Lua] events.on: rect w/h须>0 (忽略rect)");
            }
        }
        lua_pop(L, 1);
        // tick限频
        lua_getfield(L, 3, "hz");
        if (lua_isnumber(L, -1)) {
            double hz = lua_tonumber(L, -1);
            if (hz > 0.01 && hz < 1000.0) s.minInterval = 1.0 / hz;
        }
        lua_pop(L, 1);
        // (#13768) frame_slow阈值(ms, ≥0.1)
        lua_getfield(L, 3, "thresholdMs");
        if (lua_isnumber(L, -1)) {
            double th = lua_tonumber(L, -1);
            if (th >= 0.1 && th < 10000.0) s.thresholdMs = th;
        }
        lua_pop(L, 1);
        // timer参数
        lua_getfield(L, 3, "interval");
        if (lua_isnumber(L, -1)) {
            double iv = lua_tonumber(L, -1);
            if (iv >= 0.001) s.interval = iv;
        }
        lua_pop(L, 1);
        lua_getfield(L, 3, "count");
        if (lua_isnumber(L, -1)) s.fireCount = (long)lua_tointeger(L, -1);
        lua_pop(L, 1);
        // 自定义事件名过滤
        lua_getfield(L, 3, "name");
        if (lua_isstring(L, -1) && s.type == EV_CUSTOM) s.name = lua_tostring(L, -1);
        lua_pop(L, 1);
    }
    if (s.type == EV_KEY_DOWN) {
        bool any = false;
        for (int w = 0; w < 8; w++) any = any || s.keyBits[w];
        if (!any)
            for (int w = 0; w < 8; w++) s.keyBits[w] = ~0ULL;  // 缺省=全键
    }
    if (s.type == EV_TIMER) {
        if (s.interval <= 0.0) s.interval = 1.0;
        double now = evNowSec();
        s.nextFire = now + s.interval;
    }
    lua_pushvalue(L, 2);
    s.ref = luaL_ref(L, LUA_REGISTRYINDEX);
    s.id = g_evNextId++;
    g_evSubs.push_back(std::move(s));
    evRecomputeAtomics(evNowSec());
    lua_pushinteger(L, g_evSubs.back().id);
    return 1;
}

static int l_events_off(lua_State* L) {
    int id = (int)luaL_checkinteger(L, 1);
    for (auto it = g_evSubs.begin(); it != g_evSubs.end(); ++it) {
        if (it->id == id) {
            luaL_unref(L, LUA_REGISTRYINDEX, it->ref);
            g_evSubs.erase(it);
            evRecomputeAtomics(evNowSec());
            lua_pushboolean(L, 1);
            return 1;
        }
    }
    lua_pushboolean(L, 0);
    return 1;
}

// set_rect(subId, x, y, w, h | nil) → bool (#10830)
//   更新订阅的capture作用矩形(矩形随内容移动时免off/on重订阅 —
//   如棋盘锚定图片, 图片平移/缩放后棋盘矩形跟随)。
//   nil参=清除矩形(恢复全屏)。仅rect影响鼠标事件匹配/消费, 其余不变。
static int l_events_set_rect(lua_State* L) {
    int id = (int)luaL_checkinteger(L, 1);
    bool has = !lua_isnil(L, 2);
    float rx = 0, ry = 0, rw = 0, rh = 0;
    if (has) {
        rx = (float)luaL_checknumber(L, 2);
        ry = (float)luaL_checknumber(L, 3);
        rw = (float)luaL_checknumber(L, 4);
        rh = (float)luaL_checknumber(L, 5);
        if (rw <= 0 || rh <= 0) {
            luaLog("[Lua] events.set_rect: w/h须>0");
            lua_pushboolean(L, 0);
            return 1;
        }
    }
    for (auto& s : g_evSubs) {
        if (s.id != id) continue;
        s.hasRect = has;
        s.rectX = rx; s.rectY = ry; s.rectW = rw; s.rectH = rh;
        evRecomputeAtomics(evNowSec());
        lua_pushboolean(L, 1);
        return 1;
    }
    lua_pushboolean(L, 0);
    return 1;
}

static int l_events_off_all(lua_State* L) {
    int n = (int)g_evSubs.size();
    for (auto& s : g_evSubs) luaL_unref(L, LUA_REGISTRYINDEX, s.ref);
    g_evSubs.clear();
    evRecomputeAtomics(evNowSec());
    lua_pushinteger(L, n);
    return 1;
}

// emit(name, payload?) — 自定义事件同步分发(worker线程内零延迟)
// 具名订阅者handler(payload); 通配(on"custom")订阅者handler(name, payload)
static int l_events_emit(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    bool hasPayload = lua_gettop(L) >= 2 && !lua_isnil(L, 2);
    // 两阶段: 先收集匹配id(handler内可on/off订阅)
    int matched[64];
    int nMatched = 0;
    int customCap = -1;   // 独占: 最后注册且name匹配的capture订阅
    for (auto it = g_evSubs.rbegin(); it != g_evSubs.rend(); ++it) {
        if (it->type != EV_CUSTOM || !it->capture) continue;
        if (it->name.empty() || it->name == name) { customCap = it->id; break; }
    }
    for (auto& s : g_evSubs) {
        if (nMatched >= 64) break;
        if (s.type != EV_CUSTOM) continue;
        if (!s.name.empty() && s.name != name) continue;
        if (customCap >= 0 && s.id != customCap) continue;
        matched[nMatched++] = s.id;
    }
    for (int i = 0; i < nMatched; i++) {
        EvSub* s = evFindSub(matched[i]);
        if (!s) continue;
        bool wildcard = s->name.empty();
        int top = lua_gettop(L);
        if (wildcard) lua_pushstring(L, name);
        if (hasPayload) lua_pushvalue(L, wildcard ? 2 : 2);  // payload复制
        evDispatch(L, *s, (wildcard ? 1 : 0) + (hasPayload ? 1 : 0));
        lua_settop(L, top);
    }
    return 0;
}

// timer(interval, handler, opts{count}) → subId — on("timer")快捷方式
static int l_events_timer(lua_State* L) {
    double iv = (double)luaL_checknumber(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    EvSub s;
    s.type = EV_TIMER;
    s.src = cbCallerSrc(L);
    s.interval = (iv >= 0.001) ? iv : 1.0;
    if (lua_istable(L, 3)) {
        lua_getfield(L, 3, "count");
        if (lua_isnumber(L, -1)) s.fireCount = (long)lua_tointeger(L, -1);
        lua_pop(L, 1);
    }
    double now = evNowSec();
    s.nextFire = now + s.interval;
    lua_pushvalue(L, 2);
    s.ref = luaL_ref(L, LUA_REGISTRYINDEX);
    s.id = g_evNextId++;
    g_evSubs.push_back(std::move(s));
    evRecomputeAtomics(now);
    lua_pushinteger(L, g_evSubs.back().id);
    return 1;
}

// debug_key(name, down) — 程序化按键注入(与真实输入同链路; 自动化测试)
static int l_events_debug_key(lua_State* L) {
    int code = -1;
    if (lua_isstring(L, 1)) code = keyNameToCode(luaL_checkstring(L, 1));
    else if (lua_isnumber(L, 1)) code = (int)lua_tointeger(L, 1);
    bool down = lua_toboolean(L, 2);
    if (code < 0 || !g_host || !g_host->input_inject_key) {
        lua_pushboolean(L, 0);
        return 1;
    }
    g_host->input_inject_key(code, down);
    lua_pushboolean(L, 1);
    return 1;
}

// key_code(name) → glfw码; key_name(code) → 名 (键名工具)
static int l_events_key_code(lua_State* L) {
    int code = keyNameToCode(luaL_checkstring(L, 1));
    lua_pushinteger(L, code);
    return 1;
}
static int l_events_key_name(lua_State* L) {
    const char* n = keyCodeToName((int)luaL_checkinteger(L, 1));
    if (n) lua_pushstring(L, n);
    else lua_pushnil(L);
    return 1;
}

// stats() — 订阅诊断 {subs=N, types={tick=n,...}}
static int l_events_stats(lua_State* L) {
    lua_createtable(L, 0, 8);
    lua_pushinteger(L, (int)g_evSubs.size());
    lua_setfield(L, -2, "subs");
    static const char* kTypeNames[EV_TYPE_COUNT] = {
        "key", "key_up", "mouse_move", "mouse", "mouse_up", "wheel",
        "ui", "particle", "physics", "anim", "tick", "timer", "custom"};
    lua_createtable(L, 0, EV_TYPE_COUNT);
    for (auto& s : g_evSubs)
        if (s.type >= 0 && s.type < EV_TYPE_COUNT) {
            lua_getfield(L, -1, kTypeNames[s.type]);
            int c = lua_isnumber(L, -1) ? (int)lua_tointeger(L, -1) : 0;
            lua_pop(L, 1);
            lua_pushinteger(L, c + 1);
            lua_setfield(L, -2, kTypeNames[s.type]);
        }
    lua_setfield(L, -2, "types");
    return 1;
}

// callbacks_drop段3实现: 按src前缀清理事件订阅, 返回清理数(worker线程)
static size_t evDropSubsBySrc(lua_State* L, const char* prefix) {
    size_t plen = strlen(prefix);
    size_t dropped = 0, k = 0;
    for (size_t i = 0; i < g_evSubs.size(); i++) {
        const std::string& s = g_evSubs[i].src;
        if (s.size() >= plen && memcmp(s.data(), prefix, plen) == 0) {
            luaL_unref(L, LUA_REGISTRYINDEX, g_evSubs[i].ref);
            dropped++;
        } else {
            g_evSubs[k++] = std::move(g_evSubs[i]);
        }
    }
    g_evSubs.resize(k);
    if (dropped > 0) evRecomputeAtomics(evNowSec());
    return dropped;
}

// ============================================================================
// Keybind support — C callback → Lua handler dispatch via worker thread
// ============================================================================

// Static C callback for each registered keybind action (shared, uses actionId to dispatch)
static void keybindCCallback(const char* actionId, void* /*userdata*/) {
    if (!actionId) return;
    {std::lock_guard<std::mutex> lk(g_keybindMutex);
     g_keybindEvents.push_back(std::string(actionId));}
    // Wake worker thread to process
    g_taskQueueCV.notify_one();
}

// register_keybind(action_id, label, category, default_key, default_mods, display, handler_fn [, input_type])
// Registers a keybind action with default binding. When triggered, handler_fn() is called on worker thread.
// input_type (#3049 序3 通用输入方式): 0=键盘(默认) 1=鼠标键 2=滚轮 3=鼠标手势
// 4=手写笔 5=触摸 6=手柄; key 语义随类型(键盘=GLFW码/鼠标键=索引/滚轮=±1/
// 手势=(手势码<<3)|鼠标键索引)。
static int l_register_keybind(lua_State* L) {
    if (!g_host || !g_host->keybind_register_action) {
        luaLog("[Lua] keybind_register_action not available");
        lua_pushboolean(L, 0);
        return 1;
    }
    const char* action_id = luaL_checkstring(L, 1);
    const char* label = luaL_checkstring(L, 2);
    const char* category = luaL_checkstring(L, 3);
    int default_key = (int)luaL_checkinteger(L, 4);
    int default_mods = (int)luaL_optinteger(L, 5, 0);
    const char* display = luaL_optstring(L, 6, "");
    luaL_checktype(L, 7, LUA_TFUNCTION);
    int input_type = (int)luaL_optinteger(L, 8, 0);
    // luaL_ref 弹出栈顶元素: 必须显式把 handler(参数7)压栈再 ref,
    // 否则传入 input_type(参数8)时 ref 到的是数字 → "attempt to call a number value"
    lua_pushvalue(L, 7);
    int handlerRef = luaL_ref(L, LUA_REGISTRYINDEX);

    // Store handler ref
    {std::lock_guard<std::mutex> lk(g_keybindHandlerMutex);
     g_keybindHandlers[action_id] = handlerRef;}

    // Register with host
    g_host->keybind_register_action(action_id, label, category, keybindCCallback, nullptr);

    // Register default binding (type, key, mods, display)
    if (default_key > 0 && g_host->keybind_register_binding) {
        g_host->keybind_register_binding(action_id, input_type, default_key, default_mods, display);
    }

    luaLog("[Lua] Registered keybind: %s (type=%d key=%d mods=%d)", action_id, input_type, default_key, default_mods);
    lua_pushboolean(L, 1);
    return 1;
}

// ============================================================================
// (#3415) 系统托盘 — fcc.tray_* / fcc.desktop_shortcut 绑定
// 菜单点击回调: 主线程入队 → worker线程 g_luaRenderMutex 下 pcall(keybind模式)
// ============================================================================
static std::unordered_map<int, int> g_trayHandlers;   // itemId → lua ref
static std::mutex g_trayHandlerMutex;
static std::deque<int> g_trayClickEvents;             // 被点击的 itemId
static std::mutex g_trayClickMutex;
static int g_trayNextItemId = 1;

static void trayMenuCCallback(void* userdata) {
    int itemId = (int)(intptr_t)userdata;
    {std::lock_guard<std::mutex> lk(g_trayClickMutex);
     g_trayClickEvents.push_back(itemId);}
    g_taskQueueCV.notify_one();   // 唤醒worker分发lua handler
}

// (#16625) 悬浮进入/离开事件: 单槽注册(enterRef/leaveRef), worker线程分发
struct TrayHoverSlot { int enterRef = LUA_NOREF; int leaveRef = LUA_NOREF; };
static TrayHoverSlot g_trayHoverSlot;                 // 全局唯一槽(宿主API单对回调)
static std::mutex g_trayHoverMutex;
static std::deque<bool> g_trayHoverEvents;           // true=离开, false=进入

static void trayHoverEnterCB(void* /*userdata*/) {
    {std::lock_guard<std::mutex> lk(g_trayHoverMutex);
     g_trayHoverEvents.push_back(false);}
    g_taskQueueCV.notify_one();
}
static void trayHoverLeaveCB(void* /*userdata*/) {
    {std::lock_guard<std::mutex> lk(g_trayHoverMutex);
     g_trayHoverEvents.push_back(true);}
    g_taskQueueCV.notify_one();
}

// tray_show(icon?, tooltip?) → bool — 缩小为托盘(单例保护, 默认图标fcc.ico)
static int l_tray_show(lua_State* L) {
    if (!g_host || g_host->version < 55 || !g_host->tray_show) { lua_pushboolean(L, 0); return 1; }
    const char* icon = lua_isstring(L, 1) ? lua_tostring(L, 1) : nullptr;
    const char* tip = lua_isstring(L, 2) ? lua_tostring(L, 2) : nullptr;
    lua_pushboolean(L, g_host->tray_show(icon, tip) ? 1 : 0);
    return 1;
}
// tray_hide() — 恢复主窗口+移除托盘图标
static int l_tray_hide(lua_State* L) {
    if (!g_host || g_host->version < 55 || !g_host->tray_hide) { lua_pushboolean(L, 0); return 1; }
    g_host->tray_hide();
    lua_pushboolean(L, 1);
    return 1;
}
// tray_set_icon(path?) → bool — 运行期换图标(空=默认fcc.ico)
static int l_tray_set_icon(lua_State* L) {
    if (!g_host || g_host->version < 55 || !g_host->tray_set_icon) { lua_pushboolean(L, 0); return 1; }
    const char* icon = lua_isstring(L, 1) ? lua_tostring(L, 1) : nullptr;
    lua_pushboolean(L, g_host->tray_set_icon(icon) ? 1 : 0);
    return 1;
}
// tray_is_active() → bool — 当前是否托盘态
static int l_tray_is_active(lua_State* L) {
    if (!g_host || g_host->version < 55 || !g_host->tray_is_active) { lua_pushboolean(L, 0); return 1; }
    lua_pushboolean(L, g_host->tray_is_active() ? 1 : 0);
    return 1;
}
// tray_menu_add(label, fn) → itemId — 注册菜单项(fn在worker线程调用)
static int l_tray_menu_add(lua_State* L) {
    if (!g_host || g_host->version < 55 || !g_host->tray_menu_add) { lua_pushboolean(L, 0); return 1; }
    const char* label = luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    int itemId = g_trayNextItemId++;
    lua_pushvalue(L, 2);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    {std::lock_guard<std::mutex> lk(g_trayHandlerMutex); g_trayHandlers[itemId] = ref;}
    g_host->tray_menu_add(label, trayMenuCCallback, (void*)(intptr_t)itemId);
    lua_pushinteger(L, itemId);
    return 1;
}
// tray_menu_separator() — 注册分隔线
static int l_tray_menu_separator(lua_State* L) {
    if (!g_host || g_host->version < 55 || !g_host->tray_menu_separator) { lua_pushboolean(L, 0); return 1; }
    g_host->tray_menu_separator();
    lua_pushboolean(L, 1);
    return 1;
}
// tray_menu_clear() — 清空菜单项(释放全部lua handler引用)
static int l_tray_menu_clear(lua_State* L) {
    if (!g_host || g_host->version < 55 || !g_host->tray_menu_clear) { lua_pushboolean(L, 0); return 1; }
    g_host->tray_menu_clear();
    {std::lock_guard<std::mutex> lk(g_trayHandlerMutex);
     for (auto& kv : g_trayHandlers) luaL_unref(L, LUA_REGISTRYINDEX, kv.second);
     g_trayHandlers.clear();}
    lua_pushboolean(L, 1);
    return 1;
}
// tray_set_hover_events(onEnter?, onLeave?) → bool — 悬浮进入/离开事件响应
// (fn(isLeave:bool)在worker线程调用; 重复调用替换前次注册)
static int l_tray_set_hover_events(lua_State* L) {
    if (!g_host || g_host->version < 55 || !g_host->tray_set_hover_events) { lua_pushboolean(L, 0); return 1; }
    bool hasEnter = lua_isfunction(L, 1);
    bool hasLeave = lua_isfunction(L, 2);
    if (!hasEnter && !hasLeave) { lua_pushboolean(L, 0); return 1; }
    int enterRef = LUA_NOREF, leaveRef = LUA_NOREF;
    if (hasEnter) { lua_pushvalue(L, 1); enterRef = luaL_ref(L, LUA_REGISTRYINDEX); }
    if (hasLeave) { lua_pushvalue(L, 2); leaveRef = luaL_ref(L, LUA_REGISTRYINDEX); }
    {std::lock_guard<std::mutex> lk(g_trayHoverMutex);
     if (g_trayHoverSlot.enterRef != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, g_trayHoverSlot.enterRef);
     if (g_trayHoverSlot.leaveRef != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, g_trayHoverSlot.leaveRef);
     g_trayHoverSlot = {enterRef, leaveRef};}
    g_host->tray_set_hover_events(hasEnter ? trayHoverEnterCB : nullptr,
                                  hasLeave ? trayHoverLeaveCB : nullptr, nullptr);
    lua_pushboolean(L, 1);
    return 1;
}

// desktop_shortcut(name, args?, icon?) → bool — 桌面生成.lnk启动扩展/插件
static int l_desktop_shortcut(lua_State* L) {
    if (!g_host || g_host->version < 55 || !g_host->desktop_shortcut_create) { lua_pushboolean(L, 0); return 1; }
    const char* name = luaL_checkstring(L, 1);
    const char* args = lua_isstring(L, 2) ? lua_tostring(L, 2) : nullptr;
    const char* icon = lua_isstring(L, 3) ? lua_tostring(L, 3) : nullptr;
    lua_pushboolean(L, g_host->desktop_shortcut_create(name, args, icon) ? 1 : 0);
    return 1;
}

// autostart_set(enabled?, args?, allUsers?) → bool — 登录自启动注册(#16627)
// enabled默认true; allUsers=true→HKLM(非管理员弹UAC提权), false→HKCU(免提权)
static int l_autostart_set(lua_State* L) {
    if (!g_host || g_host->version < 55 || !g_host->autostart_set) { lua_pushboolean(L, 0); return 1; }
    bool enabled = lua_isboolean(L, 1) ? lua_toboolean(L, 1) : true;
    const char* args = lua_isstring(L, 2) ? lua_tostring(L, 2) : nullptr;
    bool allUsers = lua_toboolean(L, 3);
    lua_pushboolean(L, g_host->autostart_set(enabled, args, allUsers) ? 1 : 0);
    return 1;
}
// autostart_is_registered(allUsers?) → bool — 是否已注册自启动(#16627)
static int l_autostart_is_registered(lua_State* L) {
    if (!g_host || g_host->version < 55 || !g_host->autostart_is_registered) { lua_pushboolean(L, 0); return 1; }
    bool allUsers = lua_toboolean(L, 1);
    lua_pushboolean(L, g_host->autostart_is_registered(allUsers) ? 1 : 0);
    return 1;
}
// set_cursor_hidden(bool) — 隐藏/显示鼠标光标(#16628, 退出fcc强制恢复)
static int l_set_cursor_hidden(lua_State* L) {
    if (!g_host || g_host->version < 55 || !g_host->set_cursor_hidden) { lua_pushboolean(L, 0); return 1; }
    g_host->set_cursor_hidden(lua_toboolean(L, 1));
    lua_pushboolean(L, 1);
    return 1;
}
// cursor_is_hidden() → bool — 当前光标是否隐藏(#16628)
static int l_cursor_is_hidden(lua_State* L) {
    if (!g_host || g_host->version < 55 || !g_host->cursor_is_hidden) { lua_pushboolean(L, 0); return 1; }
    lua_pushboolean(L, g_host->cursor_is_hidden() ? 1 : 0);
    return 1;
}

// ---- Menu item registration ----
// Menu callbacks fire on the main thread (inside ImGui render context).
// We push an action string to g_keybindEvents queue, which the worker thread
// picks up and dispatches to the Lua handler (under g_luaRenderMutex lock).
static std::unordered_map<std::string, int> g_menuHandlers;
static std::mutex g_menuHandlerMutex;
// Extended menu metadata: visible ref (conditional visibility callback)
static std::unordered_map<std::string, int> g_menuVisibleRef;
// 可见回调上次成功求值结果(粘滞缓存) — worker持锁期间fail-open会闪现
static std::unordered_map<std::string, bool> g_menuVisibleCache;

static void menuCallbackBridge(void* userdata) {
    const char* actionId = (const char*)userdata;
    if (!actionId) return;
    {std::lock_guard<std::mutex> lk(g_keybindMutex);
     g_keybindEvents.push_back(std::string(actionId));}
    // 事件总线ui事件(menu点击)
    evPush({EV_UI, 0, 0, 0, 0, std::string(actionId)});
    g_taskQueueCV.notify_one();
}

// Bridge for menu visible callback — called from render thread (inside ImGui frame)
// Called from renderContextMenu (renderer.cpp), which runs BEFORE broadcastUIDraw.
// g_luaRenderMutex is NOT held at this point, so we lock it here to protect Lua state
// from concurrent access by the worker thread.
static bool menuVisibleBridge(void* userdata) {
    const char* actionId = (const char*)userdata;
    if (!actionId) return true;
    if (!g_L) return false;
    int visRef = 0;
    bool haveCached = false, cached = false;
    {
        std::lock_guard<std::mutex> lk(g_menuHandlerMutex);
        auto it = g_menuVisibleRef.find(actionId);
        if (it != g_menuVisibleRef.end()) visRef = it->second;
        auto cit = g_menuVisibleCache.find(actionId);
        if (cit != g_menuVisibleCache.end()) { haveCached = true; cached = cit->second; }
    }
    if (visRef == 0) return true;
    // 限时获取(防worker持锁rpc同步期间主线程阻塞死锁, 同renderDrawCallback)。
    // 超时不再fail-open(true) — 菜单打开期间逐帧求值, worker持锁做同步rpc的帧
    // 会闪现本应隐藏的项; 改返回上次成功求值的
    // 粘滞结果, 无缓存时隐藏(条件可见项未经求值不应显示)。
    std::unique_lock<std::recursive_timed_mutex> lk(g_luaRenderMutex, std::defer_lock);
    if (!lk.try_lock_for(std::chrono::milliseconds(2))) return haveCached ? cached : false;
    lua_rawgeti(g_L, LUA_REGISTRYINDEX, visRef);
    if (lua_pcall(g_L, 0, 1, 0) != LUA_OK) {
        lua_pop(g_L, 1);
        return haveCached ? cached : false;
    }
    bool vis = lua_toboolean(g_L, -1);
    lua_pop(g_L, 1);
    {std::lock_guard<std::mutex> lk(g_menuHandlerMutex);
     g_menuVisibleCache[actionId] = vis;}
    return vis;
}

static int l_register_menu_item(lua_State* L) {
    if (!g_host || !g_host->ui_register_menu) {
        luaLog("[Lua] ui_register_menu not available");
        lua_pushboolean(L, 0);
        return 1;
    }
    const char* label = luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    // CRITICAL: luaL_ref pops the TOP of the stack. The click handler is at
    // position 2 with optional args 3 (afterLabel) and 4 (visible) after it.
    // Copy it to the top so luaL_ref consumes the copy, NOT arg 4.
    lua_pushvalue(L, 2);
    int handlerRef = luaL_ref(L, LUA_REGISTRYINDEX);

    // Use label as action ID (must be unique)
    {std::lock_guard<std::mutex> lk(g_menuHandlerMutex);
     g_menuHandlers[label] = handlerRef;}

    // Also register as keybind handler so worker thread can dispatch it
    {std::lock_guard<std::mutex> lk(g_keybindHandlerMutex);
     g_keybindHandlers[label] = handlerRef;}

    // Register with host — userdata is the label string
    // Use a persistent C-string allocation to survive unordered_map rehashing
    static std::unordered_map<std::string, char*> s_menuActionPtrs;
    if (s_menuActionPtrs.find(label) == s_menuActionPtrs.end()) {
        s_menuActionPtrs[label] = _strdup(label);
    }
    g_host->ui_register_menu(label, menuCallbackBridge, s_menuActionPtrs[label]);

    // Optional: afterLabel (arg 3, string) — place after this built-in label
    // Optional: visible (arg 4, function) — conditional visibility
    if (lua_gettop(L) >= 3 && lua_isstring(L, 3)) {
        std::string afterLabel = luaL_checkstring(L, 3);
        if (g_host->ui_set_menu_after)
            g_host->ui_set_menu_after(label, afterLabel.c_str());
        int visibleRef = 0;
        if (lua_gettop(L) >= 4 && lua_isfunction(L, 4)) {
            // Same stack discipline: copy arg 4 to top, then luaL_ref consumes
            // the copy. After handlerRef's pushvalue+pop above, the stack is
            // back to [1]=label [2]=clickFn [3]=afterLabel [4]=visible.
            lua_pushvalue(L, 4);
            visibleRef = luaL_ref(L, LUA_REGISTRYINDEX);
        }
        if (visibleRef != 0 && g_host->ui_set_menu_visible) {
            // Store visibleRef in a static map keyed by label for callback bridge
            {
                std::lock_guard<std::mutex> lk(g_menuHandlerMutex);
                g_menuVisibleRef[label] = visibleRef;
            }
            g_host->ui_set_menu_visible(label, menuVisibleBridge,
                                        const_cast<char*>(s_menuActionPtrs[label]));
        }
    }

    luaLog("[Lua] Registered menu item: %s", label);
    lua_pushboolean(L, 1);
    return 1;
}

// ============================================================================
// Render-thread draw callback — drains g_drawQueue and executes on render thread
// Called via ui_register_draw, which runs inside the ImGui frame on the main/render thread.
// ============================================================================
static void renderDrawCallback(void* /*userdata*/) {
    if (!g_host) return;

    // 上一帧lua正常重建的draw队列 — on_render跳帧(worker持锁忙RPC>6ms)时
    // swap出的队列已被上帧消费为空 → 屏幕层消失一帧=UI闪烁。重放保持画面;
    // lua正常运行时缓存与本帧同步刷新(合法清空亦同步)。仅渲染线程访问。
    static std::vector<DrawCmd> s_lastDrawCmds;

    // Execute Lua render-thread UI callbacks (inside ImGui frame, safe to call ImGui)
    bool luaRan = false;
    if (g_L && !g_cbRenderUI.empty()) {
        std::vector<int> cbs;
        {std::lock_guard<std::mutex> lk(g_callbackMutex); cbs = g_cbRenderUI;}
        // 限时获取 — lua worker可能正持锁执行长rpc任务(fcc.rpc主线程
        // 同步等待主循环pump), 若此处无限阻塞抢锁 → 主线程停摆 → pump永不执行
        // → worker永等 → 互等死锁。改为12ms内拿不到就跳过本帧lua on_render
        // 回调(画面轻微停帧可接受, 主循环帧率不受损—同步往返更快); 下方
        // drawQueue段不涉lua状态, 照常执行。
        // 阈值12ms(#2104: 6→12): worker=全扩展共享线程, 壁纸系(声浪/微风/
        // 水滴)常驻负载与扩展tick叠加时偶发>6ms → ImGui面板(立即模式, 无法
        // 像屏幕层drawQueue那样跳帧重放)整帧消失=UI闪烁; 12ms仍在60fps帧
        // 预算16.6ms内(等待+2ms绘制), 覆盖常规RPC负载后ImGui面板保持连续。
        std::unique_lock<std::recursive_timed_mutex> lk(g_luaRenderMutex, std::defer_lock);
        if (lk.try_lock_for(std::chrono::milliseconds(12))) {
            // (#2748) 显式活跃声明: 屏层drawQueue重放的draw_*桥也计数activity,
            // 无法据此区分lua层是否真跑了; luaRan是权威信号 → 宿主据此走
            // "重建缓存/重放缓存"分支(预览条跳帧重放, 根治忽隐忽现)。
            if (g_host->ui_draw_set_active) g_host->ui_draw_set_active(true);
            luaRan = true;
            for (int ref : cbs) {
                // 防stale-call: 拷贝到调用之间callbacks_drop可能已摘除该ref
                // (扩展卸载, 需render锁才能unref renderUI段→本线程持锁期间
                // 不可能完成摘除, 双检闭合); registry槽位可能已被复用。
                {
                    std::lock_guard<std::mutex> lk2(g_callbackMutex);
                    if (std::find(g_cbRenderUI.begin(), g_cbRenderUI.end(),
                                  ref) == g_cbRenderUI.end())
                        continue;
                }
                int top = lua_gettop(g_L);
                lua_rawgeti(g_L, LUA_REGISTRYINDEX, ref);
                int r = lua_pcall(g_L, 0, 0, 0);
                if (r != LUA_OK) {
                    const char* err = lua_tostring(g_L, -1);
                    luaLog("[Lua] on_render error: %s", err ? err : "(unknown)");
                }
                lua_settop(g_L, top);
            }
        } else if (!cbs.empty()) {
            // (#2748) skip帧显式声明非活跃: 宿主broadcastUIDraw据此重放上帧
            // lua窗口画面(预览条不再整帧消失=忽隐忽现根治)。
            if (g_host->ui_draw_set_active) g_host->ui_draw_set_active(false);
            // 限流: 每秒最多1条(长任务期间每帧都跳, 不刷日志)
            static std::chrono::steady_clock::time_point s_lastSkipLog{};
            auto now = std::chrono::steady_clock::now();
            if (now - s_lastSkipLog >= std::chrono::seconds(1)) {
                s_lastSkipLog = now;
                luaLog("[Lua] on_render skipped: worker busy (rpc sync)");
            }
        }
    }

    std::vector<DrawCmd> cmds;
    {
        std::lock_guard<std::mutex> lk(g_drawQueueMutex);
        cmds.swap(g_drawQueue);
    }
    // 跳帧重放: lua on_render被跳过时队列必空(上帧已swap消费) → 重放上一帧
    if (luaRan) {
        s_lastDrawCmds = cmds;
    } else if (!s_lastDrawCmds.empty()) {
        cmds = s_lastDrawCmds;
    }
    for (auto& c : cmds) {
        switch (c.type) {
            case DrawCmd::TEXT:
                if (g_host->draw_text_screen)
                    g_host->draw_text_screen(c.font_family.c_str(), c.x, c.y, c.size,
                        c.r, c.g, c.b, c.a, c.text.c_str());
                break;
            case DrawCmd::TEXT_SHADOWED:
                if (g_host->draw_text_shadowed)
                    g_host->draw_text_shadowed(c.font_family.c_str(), c.x, c.y, c.size,
                        c.r, c.g, c.b, c.a,
                        c.sr, c.sg, c.sb, c.sa,
                        c.radius, c.text.c_str());
                break;
            case DrawCmd::RECT:
                if (g_host->draw_rect_screen)
                    g_host->draw_rect_screen(c.x, c.y, c.w, c.h,
                        c.r, c.g, c.b, c.a);
                break;
        }
    }
}

// ---- Deferred draw API for Lua ----
static int l_draw_clear(lua_State* L) {
    std::lock_guard<std::mutex> lk(g_drawQueueMutex);
    g_drawQueue.clear();
    return 0;
}
static int l_draw_text(lua_State* L) {
    DrawCmd c{};
    c.type = DrawCmd::TEXT;
    c.x = (float)luaL_checknumber(L, 1);
    c.y = (float)luaL_checknumber(L, 2);
    c.text = luaL_checkstring(L, 3);
    c.size = (float)luaL_optnumber(L, 4, 24.0f);
    c.r = (float)luaL_optnumber(L, 5, 1.0f);
    c.g = (float)luaL_optnumber(L, 6, 1.0f);
    c.b = (float)luaL_optnumber(L, 7, 1.0f);
    c.a = (float)luaL_optnumber(L, 8, 1.0f);
    const char* ff = lua_tostring(L, 9);
    if (ff) c.font_family = ff;
    {std::lock_guard<std::mutex> lk(g_drawQueueMutex); g_drawQueue.push_back(std::move(c));}
    return 0;
}
static int l_draw_text_shadow(lua_State* L) {
    DrawCmd c{};
    c.type = DrawCmd::TEXT_SHADOWED;
    c.x = (float)luaL_checknumber(L, 1);
    c.y = (float)luaL_checknumber(L, 2);
    c.text = luaL_checkstring(L, 3);
    c.size = (float)luaL_optnumber(L, 4, 24.0f);
    c.r = (float)luaL_optnumber(L, 5, 1.0f);
    c.g = (float)luaL_optnumber(L, 6, 1.0f);
    c.b = (float)luaL_optnumber(L, 7, 1.0f);
    c.a = (float)luaL_optnumber(L, 8, 1.0f);
    c.sr = (float)luaL_optnumber(L, 9, 0.0f);
    c.sg = (float)luaL_optnumber(L, 10, 0.0f);
    c.sb = (float)luaL_optnumber(L, 11, 0.0f);
    c.sa = (float)luaL_optnumber(L, 12, 0.86f);
    c.radius = (float)luaL_optnumber(L, 13, 2.0f);
    const char* ff = lua_tostring(L, 14);
    if (ff) c.font_family = ff;
    {std::lock_guard<std::mutex> lk(g_drawQueueMutex); g_drawQueue.push_back(std::move(c));}
    return 0;
}
static int l_draw_rect(lua_State* L) {
    DrawCmd c{};
    c.type = DrawCmd::RECT;
    c.x = (float)luaL_checknumber(L, 1);
    c.y = (float)luaL_checknumber(L, 2);
    c.w = (float)luaL_checknumber(L, 3);
    c.h = (float)luaL_checknumber(L, 4);
    c.r = (float)luaL_optnumber(L, 5, 0.0f);
    c.g = (float)luaL_optnumber(L, 6, 0.0f);
    c.b = (float)luaL_optnumber(L, 7, 0.0f);
    c.a = (float)luaL_optnumber(L, 8, 0.5f);
    {std::lock_guard<std::mutex> lk(g_drawQueueMutex); g_drawQueue.push_back(std::move(c));}
    return 0;
}
static int l_image_get_rect(lua_State* L) {
    if (!g_host || !g_host->image_get_rect_lua) { lua_pushnil(L); return 1; }
    float x, y, w, h;
    g_host->image_get_rect_lua(&x, &y, &w, &h);
    lua_pushnumber(L, x); lua_pushnumber(L, y); lua_pushnumber(L, w); lua_pushnumber(L, h);
    return 4;
}
static int l_calc_text_width(lua_State* L) {
    if (!g_host || !g_host->calc_text_width) { lua_pushnumber(L, 0); return 1; }
    const char* text = luaL_checkstring(L, 1);
    float size = (float)luaL_optnumber(L, 2, 24.0f);
    lua_pushnumber(L, g_host->calc_text_width(text, size));
    return 1;
}

// ============================================================================
// v9: Image browser Lua API
// ============================================================================

// decode_image(path, maxDim?) → rgba_string, w, h (or nil on error)
static int l_decode_image(lua_State* L) {
    if (!g_host || !g_host->decode_image_file) { lua_pushnil(L); return 1; }
    const char* path = luaL_checkstring(L, 1);
    int maxDim = (int)luaL_optinteger(L, 2, 0);
    uint8_t* buf = nullptr; int w = 0, h = 0;
    if (!g_host->decode_image_file(path, maxDim, &buf, &w, &h) || !buf) {
        lua_pushnil(L); return 1;
    }
    lua_pushlstring(L, (const char*)buf, (size_t)w * h * 4);
    lua_pushinteger(L, w);
    lua_pushinteger(L, h);
    return 3;
}

// save_image(path, rgba, w, h, format, quality?) → bool
static int l_save_image(lua_State* L) {
    if (!g_host || !g_host->save_image_file) { lua_pushboolean(L, 0); return 1; }
    const char* path = luaL_checkstring(L, 1);
    size_t len; const char* data = luaL_checklstring(L, 2, &len);
    int w = (int)luaL_checkinteger(L, 3);
    int h = (int)luaL_checkinteger(L, 4);
    const char* fmt = luaL_checkstring(L, 5);
    int q = (int)luaL_optinteger(L, 6, 0);
    if (len < (size_t)w * h * 4) { lua_pushboolean(L, 0); return 1; }
    lua_pushboolean(L, g_host->save_image_file(path, (const uint8_t*)data, w, h, fmt, q));
    return 1;
}

// list_files(dir, pattern?) → JSON string or nil
static int l_list_files(lua_State* L) {
    if (!g_host || !g_host->list_files) { lua_pushnil(L); return 1; }
    const char* dir = luaL_checkstring(L, 1);
    const char* pattern = luaL_optstring(L, 2, "*");
    // First call with null to get needed size (returns -1 if buf too small)
    char stackBuf[8192];
    int n = g_host->list_files(dir, pattern, stackBuf, sizeof(stackBuf));
    if (n >= 0) {
        lua_pushstring(L, stackBuf);
        lua_pushinteger(L, n);
        return 2;
    }
    // Buffer too small, try heap
    for (int sz = 65536; sz <= 1024*1024; sz *= 2) {
        std::vector<char> heap(sz);
        n = g_host->list_files(dir, pattern, heap.data(), sz);
        if (n >= 0) {
            lua_pushstring(L, heap.data());
            lua_pushinteger(L, n);
            return 2;
        }
    }
    lua_pushnil(L);
    return 1;
}

// get_file_path(index) → path string or nil
static int l_get_file_path(lua_State* L) {
    if (!g_host || !g_host->get_file_path_at) { lua_pushnil(L); return 1; }
    int idx = (int)luaL_checkinteger(L, 1);
    const char* s = g_host->get_file_path_at(idx);
    if (s) lua_pushstring(L, s); else lua_pushnil(L);
    return 1;
}

// get_file_size(path) → int64 bytes or -1
static int l_get_file_size(lua_State* L) {
    if (!g_host || !g_host->get_file_size) { lua_pushnumber(L, -1); return 1; }
    lua_pushnumber(L, (double)g_host->get_file_size(luaL_checkstring(L, 1)));
    return 1;
}

// get_file_modified(path) → int64 unix timestamp or -1
static int l_get_file_modified(lua_State* L) {
    if (!g_host || !g_host->get_file_modified) { lua_pushnumber(L, -1); return 1; }
    lua_pushnumber(L, (double)g_host->get_file_modified(luaL_checkstring(L, 1)));
    return 1;
}

// copy_file(src, dst) → bool
static int l_copy_file(lua_State* L) {
    if (!g_host || !g_host->copy_file) { lua_pushboolean(L, 0); return 1; }
    lua_pushboolean(L, g_host->copy_file(luaL_checkstring(L,1), luaL_checkstring(L,2)));
    return 1;
}

// move_file(src, dst) → bool
static int l_move_file(lua_State* L) {
    if (!g_host || !g_host->move_file) { lua_pushboolean(L, 0); return 1; }
    lua_pushboolean(L, g_host->move_file(luaL_checkstring(L,1), luaL_checkstring(L,2)));
    return 1;
}

// delete_file(path) → bool
static int l_delete_file(lua_State* L) {
    if (!g_host || !g_host->delete_file) { lua_pushboolean(L, 0); return 1; }
    lua_pushboolean(L, g_host->delete_file(luaL_checkstring(L,1)));
    return 1;
}

// create_dir(path) → bool
static int l_create_dir(lua_State* L) {
    if (!g_host || !g_host->create_dir) { lua_pushboolean(L, 0); return 1; }
    lua_pushboolean(L, g_host->create_dir(luaL_checkstring(L,1)));
    return 1;
}

// v10: Async thumbnail pipeline (independent from main preloader)
// request_thumbnail(path, maxDim [, priority]) — higher priority decodes sooner
static int l_request_thumbnail(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    int maxDim = (int)luaL_optinteger(L, 2, 128);
    int priority = (int)luaL_optinteger(L, 3, 0);
    if (g_host && g_host->request_thumbnail_pri)
        g_host->request_thumbnail_pri(path, maxDim, priority);
    else if (g_host && g_host->request_thumbnail)
        g_host->request_thumbnail(path, maxDim);
    return 0;
}

// poll_thumbnail(path) → texId(>0), w, h, origW, origH, durationSec OR nil (not ready yet)
// durationSec: media duration in seconds (<0 if unknown); used by music filmstrip hover tip
static int l_poll_thumbnail(lua_State* L) {
    if (!g_host || !g_host->poll_thumbnail) { lua_pushnil(L); return 1; }
    const char* path = luaL_checkstring(L, 1);
    int w = 0, h = 0, origW = 0, origH = 0;
    double durationSec = -1.0;
    unsigned int texId = g_host->poll_thumbnail(path, &w, &h, &origW, &origH, &durationSec);
    if (texId > 0) {
        lua_pushinteger(L, (lua_Integer)texId);
        lua_pushinteger(L, w);
        lua_pushinteger(L, h);
        lua_pushinteger(L, origW);
        lua_pushinteger(L, origH);
        lua_pushnumber(L, durationSec);
        return 6;
    }
    lua_pushnil(L);
    return 1;
}

// free_thumbnail(texId)
static int l_free_thumbnail(lua_State* L) {
    if (g_host && g_host->free_thumbnail)
        g_host->free_thumbnail((unsigned int)luaL_checkinteger(L, 1));
    return 0;
}

// thumbnail_revision(path) → seq(>0 = 有新一代像素待取) or 0 (#2797 预览条刷新)
static int l_thumbnail_revision(lua_State* L) {
    if (!g_host || !g_host->thumbnail_revision) { lua_pushinteger(L, 0); return 1; }
    const char* path = luaL_checkstring(L, 1);
    lua_pushinteger(L, (lua_Integer)g_host->thumbnail_revision(path));
    return 1;
}

// drop_thumbnail(path) — drop host-side cache/queue entry
static int l_drop_thumbnail(lua_State* L) {
    if (g_host && g_host->drop_thumbnail)
        g_host->drop_thumbnail(luaL_checkstring(L, 1));
    return 0;
}

// shell_refresh_thumbnail(sourcePath, coverPath) → bool
// 设为封面后刷新资源管理器缩略图(源 mtime 签名推进+封面对齐+通知)
static int l_shell_refresh_thumbnail(lua_State* L) {
    if (!g_host || !g_host->shell_refresh_thumbnail) {
        lua_pushboolean(L, 0);
        return 1;
    }
    bool ok = g_host->shell_refresh_thumbnail(luaL_checkstring(L, 1),
                                              luaL_checkstring(L, 2));
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

// grab_video_frame() → rgba_string, w, h (or nil on error)
// Copies current video frame pixels. Caller gets a fresh Lua string each call.
static int l_grab_video_frame(lua_State* L) {
    if (!g_host || !g_host->grab_video_frame) { lua_pushnil(L); return 1; }
    // Probe frame size first; if 0, try grab anyway with a large buffer
    int fw = 0, fh = 0;
    if (g_host->video_get_frame_size) g_host->video_get_frame_size(&fw, &fh);
    if (fw <= 0 || fh <= 0) {
        // Frame size unavailable — try getLastVideoSWFrame directly via grab
        // Use a generous max: 4K = 3840*2160*4
        fw = 3840; fh = 2160;
    }
    size_t sz = (size_t)fw * fh * 4;
    std::string buf(sz, '\0');
    int outW = 0, outH = 0;
    if (!g_host->grab_video_frame((uint8_t*)buf.data(), &outW, &outH) || outW <= 0 || outH <= 0) {
        lua_pushnil(L); return 1;
    }
    // Resize to actual returned dimensions
    if ((size_t)outW * outH * 4 < sz) {
        buf.resize((size_t)outW * outH * 4);
    }
    lua_pushlstring(L, buf.data(), (size_t)outW * outH * 4);
    lua_pushinteger(L, outW);
    lua_pushinteger(L, outH);
    return 3;
}

// v11: ImGui layout API
static int l_ui_begin_child(lua_State* L) {
    const char* id = luaL_checkstring(L, 1);
    float w = (float)luaL_optnumber(L, 2, 0);
    float h = (float)luaL_optnumber(L, 3, 0);
    int border = (int)luaL_optinteger(L, 4, 0);
    if (g_host && g_host->ui_begin_child) lua_pushboolean(L, g_host->ui_begin_child(id, w, h, border));
    else lua_pushboolean(L, false);
    return 1;
}
static int l_ui_end_child(lua_State* L) {
    if (g_host && g_host->ui_end_child) g_host->ui_end_child();
    return 0;
}
static int l_ui_push_style_color(lua_State* L) {
    int target = (int)luaL_checkinteger(L, 1);
    float r = (float)luaL_checknumber(L, 2);
    float g = (float)luaL_checknumber(L, 3);
    float b = (float)luaL_checknumber(L, 4);
    float a = (float)luaL_optnumber(L, 5, 1.0f);
    if (g_host && g_host->ui_push_style_color) g_host->ui_push_style_color(target, r, g, b, a);
    return 0;
}
static int l_ui_pop_style_color(lua_State* L) {
    int n = (int)luaL_optinteger(L, 1, 1);
    if (g_host && g_host->ui_pop_style_color) g_host->ui_pop_style_color(n);
    return 0;
}
static int l_ui_set_cursor_pos(lua_State* L) {
    if (g_host && g_host->ui_set_cursor_pos)
        g_host->ui_set_cursor_pos((float)luaL_checknumber(L, 1), (float)luaL_checknumber(L, 2));
    return 0;
}
static int l_ui_get_cursor_pos(lua_State* L) {
    float x = 0, y = 0;
    if (g_host && g_host->ui_get_cursor_pos) g_host->ui_get_cursor_pos(&x, &y);
    lua_pushnumber(L, x); lua_pushnumber(L, y);
    return 2;
}
static int l_ui_calc_text_size(lua_State* L) {
    const char* text = luaL_checkstring(L, 1);
    float w = 0, h = 0;
    if (g_host && g_host->ui_calc_text_size) g_host->ui_calc_text_size(text, &w, &h);
    lua_pushnumber(L, w); lua_pushnumber(L, h);
    return 2;
}
static int l_ui_invisible_button(lua_State* L) {
    const char* id = luaL_checkstring(L, 1);
    float w = (float)luaL_checknumber(L, 2);
    float h = (float)luaL_checknumber(L, 3);
    if (g_host && g_host->ui_invisible_button) lua_pushboolean(L, g_host->ui_invisible_button(id, w, h));
    else lua_pushboolean(L, false);
    return 1;
}
static int l_ui_draw_rect_filled(lua_State* L) {
    float x = (float)luaL_checknumber(L, 1);
    float y = (float)luaL_checknumber(L, 2);
    float w = (float)luaL_checknumber(L, 3);
    float h = (float)luaL_checknumber(L, 4);
    float r = (float)luaL_optnumber(L, 5, 1.0f);
    float g = (float)luaL_optnumber(L, 6, 1.0f);
    float b = (float)luaL_optnumber(L, 7, 1.0f);
    float a = (float)luaL_optnumber(L, 8, 1.0f);
    if (g_host && g_host->ui_draw_rect_filled) g_host->ui_draw_rect_filled(x, y, w, h, r, g, b, a);
    return 0;
}
static int l_ui_draw_rect_gradient_v(lua_State* L) {
    float x = (float)luaL_checknumber(L, 1);
    float y = (float)luaL_checknumber(L, 2);
    float w = (float)luaL_checknumber(L, 3);
    float h = (float)luaL_checknumber(L, 4);
    float r = (float)luaL_optnumber(L, 5, 1.0f);
    float g = (float)luaL_optnumber(L, 6, 1.0f);
    float b = (float)luaL_optnumber(L, 7, 1.0f);
    float aTop = (float)luaL_optnumber(L, 8, 0.0f);
    float aBot = (float)luaL_optnumber(L, 9, 1.0f);
    if (g_host && g_host->ui_draw_rect_gradient_v)
        g_host->ui_draw_rect_gradient_v(x, y, w, h, r, g, b, aTop, aBot);
    return 0;
}
// ui_get_scroll_y() → float
static int l_ui_get_scroll_y(lua_State* L) {
    if (g_host && g_host->ui_get_scroll_y) lua_pushnumber(L, g_host->ui_get_scroll_y());
    else lua_pushnumber(L, 0.0f);
    return 1;
}
// ui_input_text(id, buf, bufSize, hint) → modified(bool), newBuf(string)
static int l_ui_input_text(lua_State* L) {
    const char* id = luaL_checkstring(L, 1);
    size_t bufLen;
    const char* bufIn = luaL_checklstring(L, 2, &bufLen);
    int bufSize = (int)luaL_checkinteger(L, 3);
    const char* hint = luaL_optstring(L, 4, nullptr);
    if (bufSize < 1) { lua_pushboolean(L, 0); lua_pushstring(L, bufIn); return 2; }
    // Copy into mutable buffer
    char* buf = new char[bufSize];
    strncpy_s(buf, (size_t)bufSize, bufIn, _TRUNCATE);
    bool changed = false;
    if (g_host && g_host->ui_input_text) changed = g_host->ui_input_text(id, buf, bufSize, hint);
    lua_pushboolean(L, changed);
    lua_pushstring(L, buf);
    delete[] buf;
    return 2;
}

// ui_set_scroll_here_y(ratio) — scroll to make current cursor position visible
// ratio: 0.0 = top, 0.5 = center, 1.0 = bottom
static int l_ui_set_scroll_here_y(lua_State* L) {
    float ratio = (float)luaL_optnumber(L, 1, 0.5f);
    if (g_host && g_host->ui_set_scroll_here_y) g_host->ui_set_scroll_here_y(ratio);
    return 0;
}

// ---- v12: Popup / context menu / item state ----
static int l_ui_open_popup(lua_State* L) {
    if (g_host && g_host->ui_open_popup) g_host->ui_open_popup(luaL_checkstring(L, 1));
    return 0;
}
static int l_ui_begin_popup(lua_State* L) {
    if (g_host && g_host->ui_begin_popup) lua_pushboolean(L, g_host->ui_begin_popup(luaL_checkstring(L, 1)));
    else lua_pushboolean(L, false);
    return 1;
}
static int l_ui_end_popup(lua_State* L) {
    if (g_host && g_host->ui_end_popup) g_host->ui_end_popup();
    return 0;
}
static int l_ui_menu_item(lua_State* L) {
    const char* label = luaL_checkstring(L, 1);
    const char* shortcut = luaL_optstring(L, 2, nullptr);
    bool selected = lua_toboolean(L, 3) != 0;
    bool enabled = (lua_gettop(L) >= 4) ? (lua_toboolean(L, 4) != 0) : true;
    if (g_host && g_host->ui_menu_item)
        lua_pushboolean(L, g_host->ui_menu_item(label, shortcut, selected, enabled));
    else lua_pushboolean(L, false);
    return 1;
}
static int l_ui_selectable(lua_State* L) {
    const char* label = luaL_checkstring(L, 1);
    bool selected = lua_toboolean(L, 2) != 0;
    if (g_host && g_host->ui_selectable)
        lua_pushboolean(L, g_host->ui_selectable(label, selected));
    else lua_pushboolean(L, false);
    return 1;
}
static int l_ui_combo(lua_State* L) {
    const char* label = luaL_checkstring(L, 1);
    int cur = (int)luaL_checkinteger(L, 2);
    const char* items = luaL_checkstring(L, 3);
    if (g_host && g_host->ui_combo)
        lua_pushboolean(L, g_host->ui_combo(label, &cur, items));
    else lua_pushboolean(L, false);
    lua_pushinteger(L, cur);
    return 2;
}
static int l_ui_is_item_hovered(lua_State* L) {
    lua_pushboolean(L, (g_host && g_host->ui_is_item_hovered) ? g_host->ui_is_item_hovered() : false);
    return 1;
}
static int l_ui_is_item_double_clicked(lua_State* L) {
    lua_pushboolean(L, (g_host && g_host->ui_is_item_double_clicked) ? g_host->ui_is_item_double_clicked() : false);
    return 1;
}

// ---- v13: Style variables and context menu ----
static int l_ui_push_style_var_float(lua_State* L) {
    if (g_host && g_host->ui_push_style_var_float)
        g_host->ui_push_style_var_float((int)luaL_checkinteger(L, 1), (float)luaL_checknumber(L, 2));
    return 0;
}
static int l_ui_push_style_var_vec2(lua_State* L) {
    if (g_host && g_host->ui_push_style_var_vec2)
        g_host->ui_push_style_var_vec2((int)luaL_checkinteger(L, 1), (float)luaL_checknumber(L, 2), (float)luaL_checknumber(L, 3));
    return 0;
}
static int l_ui_pop_style_var(lua_State* L) {
    if (g_host && g_host->ui_pop_style_var)
        g_host->ui_pop_style_var((int)luaL_optinteger(L, 1, 1));
    return 0;
}
// v27 host API暴露: 下一个控件定宽(=ImGui::SetNextItemWidth)
// combo/slider绝对定位行布局([<][控件定宽][>]说明)必需 — SameLine后
// 默认宽度=剩余全宽会挤压同行控件
static int l_ui_set_next_item_width(lua_State* L) {
    if (g_host && g_host->ui_set_next_item_width)
        g_host->ui_set_next_item_width((float)luaL_checknumber(L, 1));
    return 0;
}
static int l_ui_begin_popup_context_item(lua_State* L) {
    if (g_host && g_host->ui_begin_popup_context_item)
        lua_pushboolean(L, g_host->ui_begin_popup_context_item(luaL_checkstring(L, 1)));
    else
        lua_pushboolean(L, false);
    return 1;
}

// ---- v42: 子菜单 + 文件列表排序 (#12470) ----
// ui_begin_menu(label[, enabled]) → bool；true 时渲染子项后必须 ui_end_menu()
static int l_ui_begin_menu(lua_State* L) {
    if (g_host && g_host->version >= 42 && g_host->ui_begin_menu) {
        const char* label = luaL_checkstring(L, 1);
        bool enabled = (lua_gettop(L) >= 2) ? (lua_toboolean(L, 2) != 0) : true;
        lua_pushboolean(L, g_host->ui_begin_menu(label, enabled));
    } else {
        lua_pushboolean(L, false);
    }
    return 1;
}
static int l_ui_end_menu(lua_State* L) {
    if (g_host && g_host->version >= 42 && g_host->ui_end_menu)
        g_host->ui_end_menu();
    return 0;
}
// sort_file_list(mode, ascending) — mode 0=名称 1=时间 2=类型 3=大小
static int l_sort_file_list(lua_State* L) {
    if (g_host && g_host->version >= 42 && g_host->sort_file_list)
        g_host->sort_file_list((int)luaL_checkinteger(L, 1), lua_toboolean(L, 2) != 0);
    return 0;
}
// get_file_sort_spec() → mode, ascending
static int l_get_file_sort_spec(lua_State* L) {
    int mode = 0, asc = 1;
    if (g_host && g_host->version >= 42 && g_host->get_file_sort_spec)
        g_host->get_file_sort_spec(&mode, &asc);
    lua_pushinteger(L, mode);
    lua_pushboolean(L, asc != 0);
    return 2;
}
// v43: 最近提交项右侧绘制矢量对勾(无字体依赖)
static int l_ui_draw_item_checkmark(lua_State* L) {
    if (g_host && g_host->version >= 43 && g_host->ui_draw_item_checkmark)
        g_host->ui_draw_item_checkmark();
    return 0;
}

// ---- v14: i18n and mouse position ----
static int l_tr(lua_State* L) {
    if (g_host && g_host->tr) {
        const char* r = g_host->tr(luaL_checkstring(L, 1));
        lua_pushstring(L, r ? r : luaL_checkstring(L, 1));
    } else {
        lua_pushstring(L, luaL_checkstring(L, 1));
    }
    return 1;
}
static int l_ui_get_mouse_pos(lua_State* L) {
    float x = 0, y = 0;
    if (g_host && g_host->ui_get_mouse_pos) g_host->ui_get_mouse_pos(&x, &y);
    lua_pushnumber(L, x); lua_pushnumber(L, y);
    return 2;
}
static int l_ui_get_mouse_wheel(lua_State* L) {
    float w = 0.0f;
    if (g_host && g_host->ui_get_mouse_wheel) w = g_host->ui_get_mouse_wheel();
    lua_pushnumber(L, w);
    return 1;
}
static int l_ui_key_ctrl(lua_State* L) {
    bool down = false;
    if (g_host && g_host->ui_key_ctrl) down = g_host->ui_key_ctrl();
    lua_pushboolean(L, down ? 1 : 0);
    return 1;
}
// v44: Shift键态(滚轮精细步进用, host version>=44才可用)
static int l_ui_key_shift(lua_State* L) {
    bool down = false;
    if (g_host && g_host->version >= 44 && g_host->ui_key_shift)
        down = g_host->ui_key_shift();
    lua_pushboolean(L, down ? 1 : 0);
    return 1;
}
static int l_ui_mouse_down(lua_State* L) {
    int button = (int)luaL_optinteger(L, 1, 0);
    bool down = false;
    if (g_host && g_host->ui_mouse_down) down = g_host->ui_mouse_down(button);
    lua_pushboolean(L, down ? 1 : 0);
    return 1;
}
// v40 #10830: 输入单键电平查询(轮询, 与events事件接口互补)。
// key_down(名|码): 键盘 — 参数为键名字符串("a"/"left_shift"...同events
// keys过滤/key_code键空间)或GLFW数字码; 权威源=宿主WndProc驱动状态
// (失焦清零)。mouse_down(0|1|2): 鼠标 — 编码与events鼠标事件一致
// (0=左 1=中 2=右), 源=GetAsyncKeyState(与宿主拖拽判定同源)。
static int l_key_down(lua_State* L) {
    int code = -1;
    if (lua_isstring(L, 1)) {
        code = keyNameToCode(lua_tostring(L, 1));
        if (code < 0) {
            lua_pushnil(L);   // 未知键名 → nil(区别于false=未按下)
            return 1;
        }
    } else {
        code = (int)luaL_checkinteger(L, 1);
    }
    bool down = false;
    if (code >= 0 && code < 512 && g_host && g_host->key_down)
        down = g_host->key_down(code);
    lua_pushboolean(L, down ? 1 : 0);
    return 1;
}
static int l_mouse_down(lua_State* L) {
    int button = (int)luaL_optinteger(L, 1, 0);
    bool down = false;
    if (button >= 0 && button <= 2 && g_host && g_host->mouse_down)
        down = g_host->mouse_down(button);
    lua_pushboolean(L, down ? 1 : 0);
    return 1;
}
static int l_get_language(lua_State* L) {
    if (g_host && g_host->get_language) {
        const char* r = g_host->get_language();
        lua_pushstring(L, r ? r : "en_US");
    } else {
        lua_pushstring(L, "en_US");
    }
    return 1;
}
static int l_add_translation(lua_State* L) {
    const char* lang = luaL_checkstring(L, 1);
    const char* key   = luaL_checkstring(L, 2);
    const char* val   = luaL_checkstring(L, 3);
    if (g_host && g_host->add_translation) g_host->add_translation(lang, key, val);
    return 0;
}
// v41 (#2400): 自定义语种注册 — code+显示名入可选列表(设置面板可选可切换)。
static int l_add_language(lua_State* L) {
    if (!g_host || g_host->version < 41 || !g_host->add_language) { lua_pushboolean(L, 0); return 1; }
    g_host->add_language(luaL_checkstring(L, 1), luaL_optstring(L, 2, ""));
    lua_pushboolean(L, 1);
    return 1;
}
// v41 (#2400): 从任意路径读取语言配置json合并 — fcc.load_language_file(path[,lang])。
// json形态: 单语种{name,translations}(此时lang必需)/{languages:{code:{...}}}/dumpAll。
static int l_load_language_file(lua_State* L) {
    if (!g_host || g_host->version < 41 || !g_host->load_language_file_json) { lua_pushboolean(L, 0); return 1; }
    bool ok = g_host->load_language_file_json(luaL_checkstring(L, 1), luaL_optstring(L, 2, ""));
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}
// v41 (#2400): 可选语种清单(含运行期注册) → {{code=,name=}...}; name空=显示code。
static int l_languages(lua_State* L) {
    if (!g_host || g_host->version < 41 || !g_host->list_languages_json) { lua_pushnil(L); return 1; }
    const char* j = g_host->list_languages_json();
    if (!j) { lua_pushnil(L); return 1; }
    const char* p = j;
    lua_push_json_value(L, p, p + strlen(j));
    return 1;
}
// v41 (#2400): 切换当前语言到已注册code(与设置面板radio同语义: 应用+持久化)。
static int l_set_language(lua_State* L) {
    if (!g_host || g_host->version < 41 || !g_host->set_language) { lua_pushboolean(L, 0); return 1; }
    lua_pushboolean(L, g_host->set_language(luaL_checkstring(L, 1)) ? 1 : 0);
    return 1;
}
// v29: request lyrics rebuild for a music path (thread-safe enqueue;
// host consumes on the main thread next frame). Returns true if accepted.
static int l_rebuild_lyrics(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    if (g_host && g_host->rebuild_lyrics && path && path[0]) {
        g_host->rebuild_lyrics(path);
        lua_pushboolean(L, 1);
    } else {
        lua_pushboolean(L, 0);
    }
    return 1;
}
static int l_remove_file_from_list(lua_State* L) {
    if (!g_host || !g_host->remove_file_from_list) { lua_pushinteger(L, 0); return 1; }
    lua_pushinteger(L, (lua_Integer)g_host->remove_file_from_list(luaL_checkstring(L, 1)));
    return 1;
}
static int l_add_file_to_list(lua_State* L) {
    if (!g_host || !g_host->add_file_to_list) { lua_pushboolean(L, 0); return 1; }
    lua_pushboolean(L, g_host->add_file_to_list(luaL_checkstring(L, 1)) ? 1 : 0);
    return 1;
}

// ---- v30: Env 单例访问 (host->version >= 30) ----
static bool hostHasEnvApi() {
    return g_host && g_host->version >= 30 && g_host->env_get_json &&
           g_host->env_set_json && g_host->env_list_json;
}

// fcc.env_get(name) → 值(自动JSON解码; 字段不存在返回nil)
static int l_env_get(lua_State* L) {
    if (!hostHasEnvApi()) { lua_pushnil(L); return 1; }
    const char* name = luaL_checkstring(L, 1);
    const char* j = g_host->env_get_json(name);
    if (!j) { lua_pushnil(L); return 1; }
    const char* p = j;
    lua_push_json_value(L, p, p + strlen(j));
    return 1;
}

// fcc.env_set(name, value) → bool
static int l_env_set(lua_State* L) {
    if (!hostHasEnvApi()) { lua_pushboolean(L, 0); return 1; }
    const char* name = luaL_checkstring(L, 1);
    std::string json;
    json_encode_value(L, 2, json);
    lua_pushboolean(L, g_host->env_set_json(name, json.c_str()) == 0 ? 1 : 0);
    return 1;
}

// fcc.env_list([prefix]) → {{name=,type=,readOnly=,desc=},...} (nil=host不支持)
static int l_env_list(lua_State* L) {
    if (!hostHasEnvApi()) { lua_pushnil(L); return 1; }
    const char* prefix = lua_isstring(L, 1) ? lua_tostring(L, 1) : "";
    const char* j = g_host->env_list_json(prefix);
    if (!j) { lua_newtable(L); return 1; }
    const char* p = j;
    lua_push_json_value(L, p, p + strlen(j));
    return 1;
}

// prefix 参数打包 {"prefix": "..."} (env_dump/env_list 用)
static std::string prefixArgJson(lua_State* L) {
    std::string out = "{\"prefix\":";
    if (lua_isstring(L, 1)) {
        json_encode_string(lua_tostring(L, 1), strlen(lua_tostring(L, 1)), out);
    } else {
        out += "\"\"";
    }
    out += "}";
    return out;
}

// ============================================================================
// v46: Node/Entity 引擎 API — fcc.node.* (refine-plan §3.4 / P0)
// 宿主通道: g_host->engine_rpc(op, jsonArgs) → JSON(内部主线程路由执行);
// 节点句柄 = 数字 id(engine Object::id, 会话内稳定, 销毁后失效安全)。
// ============================================================================

static bool nodeEngineReady() {
    return g_host && g_host->version >= 46 && g_host->engine_rpc;
}

// 参数 idx: 数字 id 或字符串 path → JSON 片段 "id":N / "path":".."
static std::string nodeTargetJson(lua_State* L, int idx) {
    if (lua_type(L, idx) == LUA_TNUMBER)
        return "\"id\":" + std::to_string((long long)lua_tonumber(L, idx));
    const char* s = lua_tostring(L, idx);
    if (s && *s) {
        std::string out = "\"path\":";
        json_encode_string(s, strlen(s), out);
        return out;
    }
    return {};
}

// 统一调用: engine_rpc(op, args) → 解码 JSON 推栈(失败 nil)
static int nodeRpcCall(lua_State* L, const char* op, const std::string& argsJson) {
    if (!nodeEngineReady()) { lua_pushnil(L); return 1; }
    const char* r = g_host->engine_rpc(op, argsJson.c_str());
    if (!r) { lua_pushnil(L); return 1; }
    const char* p = r;
    lua_push_json_value(L, p, p + strlen(r));
    return 1;
}

// registry 表: node 事件 subId → lua 回调(惰性创建)
static int g_nodeSubsTable = 0;
static void nodeSubsEnsure(lua_State* L) {
    if (g_nodeSubsTable) return;
    lua_newtable(L);
    g_nodeSubsTable = luaL_ref(L, LUA_REGISTRYINDEX);
}

// fcc.node.create({class="Node", name=, parent=|parentId=, props={...}})
//   → {id=,path=,className=}(props 被拒键在 rejected) | nil
static int l_node_create(lua_State* L) {
    if (!nodeEngineReady()) { lua_pushnil(L); return 1; }
    if (!lua_istable(L, 1)) { lua_pushnil(L); return 1; }
    std::string args = "{";
    bool first = true;
    auto addStr = [&](const char* key) {
        lua_getfield(L, 1, key);
        // 数字判断必须前置: lua_isstring 对 number 也返回 true(Lua 语义),
        // 否则 id 数字被 lua_tostring 强转文本 → "parent":"3" 挂错位置
        if (lua_type(L, -1) == LUA_TNUMBER) {
            if (!first) args += ",";
            args += "\"";
            args += key;
            args += "\":";
            args += std::to_string((long long)lua_tonumber(L, -1));
            first = false;
        } else if (lua_isstring(L, -1) && *lua_tostring(L, -1)) {
            if (!first) args += ",";
            args += "\"";
            args += key;
            args += "\":";
            std::string v;
            json_encode_string(lua_tostring(L, -1), strlen(lua_tostring(L, -1)), v);
            args += v;
            first = false;
        }
        lua_pop(L, 1);
    };
    addStr("class");
    addStr("name");
    addStr("parent");
    addStr("parentId");
    lua_getfield(L, 1, "props");
    if (lua_istable(L, -1)) {
        if (!first) args += ",";
        args += "\"props\":";
        std::string v;
        // 绝对索引: json_encode_value 内部 lua_pushnil 会使负索引失效
        // (-1 变 nil → lua_next 对 nil 迭代 = lua panic, #2719 崩溃实测)
        json_encode_value(L, lua_gettop(L), v);
        args += v;
        first = false;
    }
    lua_pop(L, 1);
    args += "}";
    return nodeRpcCall(L, "create", args);
}

// fcc.node.find(path|id) → {id,className,name,path} | nil
static int l_node_find(lua_State* L) {
    std::string t = nodeTargetJson(L, 1);
    if (t.empty()) { lua_pushnil(L); return 1; }
    return nodeRpcCall(L, "find", "{" + t + "}");
}

// fcc.node.info(id|path) → 节点详情(含 children) | nil
static int l_node_info(lua_State* L) {
    std::string t = nodeTargetJson(L, 1);
    if (t.empty()) { lua_pushnil(L); return 1; }
    return nodeRpcCall(L, "info", "{" + t + "}");
}

// fcc.node.get(id|path, key) → value | nil
static int l_node_get(lua_State* L) {
    std::string t = nodeTargetJson(L, 1);
    const char* key = luaL_checkstring(L, 2);
    if (t.empty()) { lua_pushnil(L); return 1; }
    std::string args = "{" + t + ",\"key\":";
    json_encode_string(key, strlen(key), args);
    args += "}";
    return nodeRpcCall(L, "get", args);
}

// fcc.node.set(id|path, key, value) → true | {error=}|false
static int l_node_set(lua_State* L) {
    std::string t = nodeTargetJson(L, 1);
    const char* key = luaL_checkstring(L, 2);
    if (t.empty()) { lua_pushboolean(L, 0); return 1; }
    std::string args = "{" + t + ",\"key\":";
    json_encode_string(key, strlen(key), args);
    args += ",\"value\":";
    std::string v;
    json_encode_value(L, 3, v);
    args += v;
    args += "}";
    return nodeRpcCall(L, "set", args);
}

// fcc.node.emit(id|path, sig[, args]) → 结果表
static int l_node_emit(lua_State* L) {
    std::string t = nodeTargetJson(L, 1);
    const char* sig = luaL_checkstring(L, 2);
    if (t.empty()) { lua_pushnil(L); return 1; }
    std::string args = "{" + t + ",\"sig\":";
    json_encode_string(sig, strlen(sig), args);
    args += ",\"args\":";
    std::string v;
    json_encode_value(L, 3, v);
    args += v;
    args += "}";
    return nodeRpcCall(L, "emit", args);
}

// fcc.node.on(id|path, sig, callback) → subId | nil
//   回调签名: fn(nodeId, sigName, argsTable); destroy 后自动摘除。
static int l_node_on(lua_State* L) {
    if (!nodeEngineReady()) { lua_pushnil(L); return 1; }
    luaL_checktype(L, 3, LUA_TFUNCTION);
    std::string t = nodeTargetJson(L, 1);
    const char* sig = luaL_checkstring(L, 2);
    if (t.empty()) { lua_pushnil(L); return 1; }
    std::string args = "{" + t + ",\"sig\":";
    json_encode_string(sig, strlen(sig), args);
    args += "}";
    const char* r = g_host->engine_rpc("on", args.c_str());
    if (!r) { lua_pushnil(L); return 1; }
    const char* p = r;
    lua_push_json_value(L, p, p + strlen(r));       // {subId=N} 或 {error=..}
    if (!lua_istable(L, -1)) { lua_pop(L, 1); lua_pushnil(L); return 1; }
    lua_getfield(L, -1, "subId");
    if (!lua_isnumber(L, -1)) { lua_pop(L, 2); lua_pushnil(L); return 1; }
    lua_Integer subId = lua_tointeger(L, -1);
    lua_pop(L, 2);                                   // subId 值 + 结果表
    nodeSubsEnsure(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, g_nodeSubsTable);
    lua_pushvalue(L, 3);
    lua_rawseti(L, -2, (int)subId);
    lua_pop(L, 1);
    lua_pushinteger(L, subId);
    return 1;
}

// fcc.node.off(subId) → true | false
static int l_node_off(lua_State* L) {
    if (!nodeEngineReady()) { lua_pushboolean(L, 0); return 1; }
    lua_Integer subId = luaL_checkinteger(L, 1);
    std::string args = "{\"subId\":" + std::to_string((long long)subId) + "}";
    const char* r = g_host->engine_rpc("off", args.c_str());
    bool ok = r && strstr(r, "\"ok\":true") != nullptr;
    if (g_nodeSubsTable) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, g_nodeSubsTable);
        if (lua_istable(L, -1)) {
            lua_pushnil(L);
            lua_rawseti(L, -2, (int)subId);
        }
        lua_pop(L, 1);
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

// fcc.node.destroy(id|path) → 结果表
static int l_node_destroy(lua_State* L) {
    std::string t = nodeTargetJson(L, 1);
    if (t.empty()) { lua_pushnil(L); return 1; }
    return nodeRpcCall(L, "destroy", "{" + t + "}");
}

// fcc.node.rename(id|path, newName) → {ok,path} | nil
static int l_node_rename(lua_State* L) {
    std::string t = nodeTargetJson(L, 1);
    const char* nn = luaL_checkstring(L, 2);
    if (t.empty()) { lua_pushnil(L); return 1; }
    std::string args = "{" + t + ",\"name\":";
    json_encode_string(nn, strlen(nn), args);
    args += "}";
    return nodeRpcCall(L, "rename", args);
}

// fcc.node.tree([path[, depth]]) → 子树表
static int l_node_tree(lua_State* L) {
    std::string args = "{";
    if (lua_isstring(L, 1) && *lua_tostring(L, 1)) {
        args += "\"path\":";
        std::string v;
        json_encode_string(lua_tostring(L, 1), strlen(lua_tostring(L, 1)), v);
        args += v;
        args += ",";
    }
    if (lua_type(L, 2) == LUA_TNUMBER)
        args += "\"depth\":" + std::to_string((long long)lua_tonumber(L, 2)) + ",";
    if (args.back() == ',') args.pop_back();
    args += "}";
    return nodeRpcCall(L, "tree", args);
}

// fcc.node.classes() → {"Node",...}
static int l_node_classes(lua_State* L) {
    return nodeRpcCall(L, "classes", "{}");
}

// fcc.node.list_props(id|path) → 属性元信息数组
static int l_node_list_props(lua_State* L) {
    std::string t = nodeTargetJson(L, 1);
    if (t.empty()) { lua_pushnil(L); return 1; }
    return nodeRpcCall(L, "list_props", "{" + t + "}");
}

// fcc.node.stats() → {nodes,deferred,subs,events,tick}
static int l_node_stats(lua_State* L) {
    return nodeRpcCall(L, "stats", "{}");
}

// node 引擎事件 drain(worker 线程, 持 Lua state; engine_rpc 内部经
// mainThreadSync 路由主线程 —— 主循环每帧必达 pump, 无互等闭环)
static void nodeDrainEvents() {
    if (!nodeEngineReady() || !g_L) return;
    const char* r = g_host->engine_rpc("poll_events", "{}");
    if (!r || !*r) return;
    std::lock_guard<std::recursive_timed_mutex> rlk(g_luaRenderMutex);
    lua_State* L = g_L;
    int top = lua_gettop(L);
    const char* p = r;
    lua_push_json_value(L, p, p + strlen(r));       // {events=[..],dropped=N}
    if (!lua_istable(L, -1)) { lua_settop(L, top); return; }
    lua_getfield(L, -1, "events");
    if (!lua_istable(L, -1)) { lua_settop(L, top); return; }
    if (!g_nodeSubsTable) { lua_settop(L, top); return; }   // 无订阅早退
    lua_rawgeti(L, LUA_REGISTRYINDEX, g_nodeSubsTable);
    if (!lua_istable(L, -1)) { lua_settop(L, top); return; }
    int n = (int)lua_objlen(L, -2);                  // events 数组长度
    for (int i = 1; i <= n; ++i) {
        lua_rawgeti(L, -2, i);                       // event 表
        if (!lua_istable(L, -1)) { lua_pop(L, 1); continue; }
        lua_getfield(L, -1, "subId");
        lua_Integer subId = lua_tointeger(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, -1, "id");
        lua_Integer nid = lua_tointeger(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, -1, "sig");
        const char* sig = lua_tostring(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, -1, "args");                 // 留栈作回调参数
        lua_rawgeti(L, -3, (int)subId);              // 回调 fn
        if (lua_isfunction(L, -1)) {
            // 栈: [subs][-3] event[-2]? 事件遍历中精确栈顶: args,fn
            lua_pushinteger(L, nid);
            lua_pushstring(L, sig ? sig : "");
            lua_pushvalue(L, -4);                    // args 复制(fn=-1,nid,sig,args原=-4)
            if (lua_pcall(L, 3, 0, 0) != LUA_OK) {
                const char* err = lua_tostring(L, -1);
                luaLog("[Lua] fcc.node event error(sub %lld): %s",
                       (long long)subId, err ? err : "(unknown)");
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);                           // 非函数(已 off)
        }
        lua_pop(L, 2);                               // args + event
    }
    lua_settop(L, top);
}


// fcc.env_dump([prefix]) → {name=value,...} (nil=host不支持)
static int l_env_dump(lua_State* L) {
    if (!hostHasEnvApi() || !g_host->fcc_rpc) { lua_pushnil(L); return 1; }
    std::string args = prefixArgJson(L);
    const char* r = g_host->fcc_rpc("env", "dump", args.c_str());
    if (!r) { lua_pushnil(L); return 1; }
    const char* p = r;
    lua_push_json_value(L, p, p + strlen(r));
    return 1;
}

// fcc.rpc(domain, op [, argsTable]) → 结果(自动JSON解码; 无rpc支持返回nil)
static int l_rpc(lua_State* L) {
    if (!g_host || g_host->version < 30 || !g_host->fcc_rpc) {
        lua_pushnil(L); return 1;
    }
    // #2077(v35): 标记lua worker调用者(经host API桥, 实现见particle_ui.cpp)
    // — rpcOnOwnerSync据此短超时(250ms): owner忙(shader编译0.3~7s)时10s
    // 阻塞=lua worker全停(tick/key/on_render冻结)
    if (g_host->version >= 35 && g_host->mark_rpc_caller_lua_worker)
        g_host->mark_rpc_caller_lua_worker();
    const char* domain = luaL_checkstring(L, 1);
    const char* op = luaL_checkstring(L, 2);
    std::string args = "{}";
    if (!lua_isnoneornil(L, 3)) {
        args.clear();
        json_encode_value(L, 3, args);
    }
    // particle/shader 域注入调用者脚本源(_caller, JSON转义) —
    // particle: register_type 记录注册者, 扩展卸载时 kill_types_by_src
    // 按包前缀清粒子(#2059);
    // shader: set_inject 记录注入属主归属(#9628 扩展着色器编译状态显示)。
    // 其余字段消费方按 key 读取, 多余键无影响。
    if (domain && (strcmp(domain, "particle") == 0 ||
                   strcmp(domain, "shader") == 0) && args.size() >= 2) {
        std::string src = cbCallerSrc(L);
        if (!src.empty()) {
            // JSON字符串转义(含控制字符/换行) — 手写只转 \ " 会让多行脚本的
            // args JSON 非法→宿主解析失败→本域 rpc 参数全部丢失(静默空args)
            std::string esc;
            json_encode_string(src.c_str(), src.size(), esc);
            if (esc.size() >= 2 && esc.front() == '"' && esc.back() == '"')
                esc = esc.substr(1, esc.size() - 2);
            if (args == "{}") args = "{\"_caller\":\"" + esc + "\"}";
            else args.insert(args.size() - 1, ",\"_caller\":\"" + esc + "\"");
        }
    }
    const char* r = g_host->fcc_rpc(domain, op, args.c_str());
    if (!r) { lua_pushnil(L); return 1; }
    const char* p = r;
    lua_push_json_value(L, p, p + strlen(r));
    return 1;
}

// ============================================================================
// (#2951) fcc.ui_mouse/ui_click/ui_key/ui_type — 编辑器键鼠注入(验收基础设施)
// 经 editor RPC input op → PostMessageW(主窗口), 与真实键鼠完全同链路(WndProc→
// imgui 后端→InputQueueCharacters/MousePos)。坐标=客户区像素; down/up 成对。
// ============================================================================
static const char* uiRpcCall(lua_State* L, const std::string& args) {
    if (!g_host || g_host->version < 30 || !g_host->fcc_rpc) return nullptr;
    if (g_host->version >= 35 && g_host->mark_rpc_caller_lua_worker)
        g_host->mark_rpc_caller_lua_worker();
    return g_host->fcc_rpc("editor", "input", args.c_str());
}
static void uiRpcPush(lua_State* L, const char* r) {
    if (!r) { lua_pushnil(L); return; }
    const char* p = r;
    lua_push_json_value(L, p, p + strlen(r));
}
// fcc.ui_move(x,y) / fcc.ui_mouse(x,y)=move+同坐标(别名): 移动光标(客户区像素)
static int l_ui_mouse(lua_State* L) {
    int x = (int)luaL_checknumber(L, 1), y = (int)luaL_checknumber(L, 2);
    char buf[64]; snprintf(buf, sizeof buf, "{\"action\":\"move\",\"x\":%d,\"y\":%d}", x, y);
    uiRpcPush(L, uiRpcCall(L, buf)); return 1;
}
// fcc.ui_click(x,y[,button="left"]) — 同批 move→down→up(连续投递不被物理输入插队)
static int l_ui_click(lua_State* L) {
    int x = (int)luaL_checknumber(L, 1), y = (int)luaL_checknumber(L, 2);
    const char* btn = lua_isnoneornil(L, 3) ? "left" : luaL_checkstring(L, 3);
    std::string a = "{\"events\":[{\"action\":\"move\",\"x\":" + std::to_string(x) +
                    ",\"y\":" + std::to_string(y) + "}," +
                    "{\"action\":\"down\",\"button\":\"" + btn + "\",\"x\":" + std::to_string(x) +
                    ",\"y\":" + std::to_string(y) + "}," +
                    "{\"action\":\"up\",\"button\":\"" + btn + "\",\"x\":" + std::to_string(x) +
                    ",\"y\":" + std::to_string(y) + "}]}";
    uiRpcPush(L, uiRpcCall(L, a)); return 1;
}
// fcc.ui_key(name) — WM_KEYDOWN+WM_KEYUP 成对(backspace/enter/left/.../a-z/0-9)
static int l_ui_key(lua_State* L) {
    const char* k = luaL_checkstring(L, 1);
    std::string a = std::string("{\"action\":\"key\",\"key\":\"") + k + "\"}";
    uiRpcPush(L, uiRpcCall(L, a)); return 1;
}
// fcc.ui_type(str) — 逐 UTF-16 单元 WM_CHAR(IME 同链, 落 InputQueueCharacters)
static int l_ui_type(lua_State* L) {
    const char* s = luaL_checkstring(L, 1);
    std::string esc;
    for (const char* p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') { esc += '\\'; esc += (char)c; }
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); esc += b; }
        else esc += (char)c;
    }
    std::string a = "{\"action\":\"char\",\"text\":\"" + esc + "\"}";
    uiRpcPush(L, uiRpcCall(L, a)); return 1;
}

// ============================================================================
// fcc.pay.* — 插件/扩展单独付费(经宿主 extpay RPC域; fcc 仅记录/查询本机
// 付费状态, 支付与激活完全由插件作者自行管理)
//   fcc.pay.info([id]) → {paid,trial_left,expired,trial_days,trial_start,...}
//     id 缺省=调用者所在扩展包名(extensions/<pkg>/ 或 lua/<name>.lua 推导)
//   fcc.pay.record([id,] data) → bool  验证用户付费凭证后记录已付费
//   fcc.pay.open_dialog([id]) → bool   弹出付费入口对话框
//   fcc.pay.declare({id=,paid=,price=,trial_days=,pay_url=,pay_desc=,name=})
//     登记付费声明(本地扩展无仓库清单时自声明; 供列表/对话框展示)
// ============================================================================
// 调用者默认记账id: 脚本来源路径 → extensions/<pkg> | lua/<name>.lua
static std::string payDefaultId(lua_State* L) {
    std::string src = cbCallerSrc(L);
    if (src.empty()) return "";
    std::replace(src.begin(), src.end(), '\\', '/');
    size_t p = src.find("extensions/");
    if (p != std::string::npos) {
        size_t a = p + strlen("extensions/");
        size_t b = src.find('/', a);
        if (b != std::string::npos && b > a) return src.substr(a, b - a);
    }
    p = src.find("lua/");
    if (p != std::string::npos) {
        size_t a = p + 4;
        size_t b = src.find('/', a);
        return (b == std::string::npos) ? src.substr(a) : src.substr(a, b - a);
    }
    return "";
}

static bool hostHasRpc() {
    return g_host && g_host->version >= 30 && g_host->fcc_rpc;
}

static int l_pay_info(lua_State* L) {
    if (!hostHasRpc()) { lua_pushnil(L); return 1; }
    std::string id = lua_isstring(L, 1) ? lua_tostring(L, 1) : payDefaultId(L);
    if (id.empty()) { lua_pushnil(L); return 1; }
    std::string args = "{\"id\":";
    json_encode_string(id.c_str(), id.size(), args);
    args += "}";
    const char* r = g_host->fcc_rpc("extpay", "query", args.c_str());
    if (!r) { lua_pushnil(L); return 1; }
    const char* p = r;
    lua_push_json_value(L, p, p + strlen(r));
    return 1;
}

static int l_pay_record(lua_State* L) {
    std::string id;
    int di = 1;
    if (lua_isstring(L, 1) && !lua_isnoneornil(L, 2)) {
        id = lua_tostring(L, 1);
        di = 2;
    } else {
        id = payDefaultId(L);
    }
    std::string data = lua_isstring(L, di) ? lua_tostring(L, di) : "";
    if (!hostHasRpc() || id.empty()) { lua_pushboolean(L, 0); return 1; }
    std::string args = "{\"id\":";
    json_encode_string(id.c_str(), id.size(), args);
    args += ",\"data\":";
    json_encode_string(data.c_str(), data.size(), args);
    args += "}";
    const char* r = g_host->fcc_rpc("extpay", "record", args.c_str());
    bool ok = r && strstr(r, "\"ok\":true") != nullptr;
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

static int l_pay_open_dialog(lua_State* L) {
    if (!hostHasRpc()) { lua_pushboolean(L, 0); return 1; }
    std::string id = lua_isstring(L, 1) ? lua_tostring(L, 1) : payDefaultId(L);
    if (id.empty()) { lua_pushboolean(L, 0); return 1; }
    std::string args = "{\"id\":";
    json_encode_string(id.c_str(), id.size(), args);
    args += "}";
    const char* r = g_host->fcc_rpc("extpay", "dialog", args.c_str());
    lua_pushboolean(L, (r && strstr(r, "\"ok\":true")) ? 1 : 0);
    return 1;
}

static int l_pay_declare(lua_State* L) {
    if (!hostHasRpc() || !lua_istable(L, 1)) {
        lua_pushboolean(L, 0);
        return 1;
    }
    std::string id, price, payUrl, payDesc, name;
    bool paid = false;
    int trialDays = 30;
    auto sField = [&](const char* k, std::string& out) {
        lua_getfield(L, 1, k);
        if (lua_isstring(L, -1)) out = lua_tostring(L, -1);
        lua_pop(L, 1);
    };
    sField("id", id);
    sField("price", price);
    sField("pay_url", payUrl);
    sField("pay_desc", payDesc);
    sField("name", name);
    lua_getfield(L, 1, "paid");
    if (lua_isboolean(L, -1)) paid = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    lua_getfield(L, 1, "trial_days");
    if (lua_isnumber(L, -1)) trialDays = (int)lua_tointeger(L, -1);
    lua_pop(L, 1);
    if (id.empty()) id = payDefaultId(L);
    if (id.empty()) { lua_pushboolean(L, 0); return 1; }
    std::string args = std::string("{\"id\":");
    json_encode_string(id.c_str(), id.size(), args);
    args += ",\"paid\":";
    args += paid ? "true" : "false";
    args += ",\"trial_days\":";
    args += std::to_string(trialDays);
    args += ",\"price\":";
    json_encode_string(price.c_str(), price.size(), args);
    args += ",\"pay_url\":";
    json_encode_string(payUrl.c_str(), payUrl.size(), args);
    args += ",\"pay_desc\":";
    json_encode_string(payDesc.c_str(), payDesc.size(), args);
    args += ",\"name\":";
    json_encode_string(name.c_str(), name.size(), args);
    args += "}";
    const char* r = g_host->fcc_rpc("extpay", "decl", args.c_str());
    lua_pushboolean(L, (r && strstr(r, "\"ok\":true")) ? 1 : 0);
    return 1;
}

// ============================================================================
// fcc.compile(srcPath[, dstPath][, strip]) — 源码 → LuaJIT 字节码(发布工具)
//   读 srcPath(luaL_loadbuffer, chunkname="@srcPath") → string.dump(f, strip)
//   → dstPath 给定则落盘(二进制); 恒返回字节码字符串。
//   失败: nil, 错误消息。strip 缺省 true(去调试信息; false 保留行号便于排错)。
//   字节码与 fcc 内嵌 LuaJIT 完全同版本 — 发布者无需自备 luajit.exe。
// ============================================================================
static int l_compile(lua_State* L) {
    const char* srcPath = luaL_checkstring(L, 1);
    const char* dstPath = lua_isstring(L, 2) ? lua_tostring(L, 2) : nullptr;
    int strip = lua_isnoneornil(L, 3) ? 1 : lua_toboolean(L, 3);
    if (!pluginIoAllowed(srcPath, false)) {  // v54: .lua不在白名单(发布工具, 开"安全"开关后可用)
        lua_pushnil(L);
        lua_pushfstring(L, "compile source blocked by security policy: %s", srcPath);
        return 2;
    }
    FILE* f = fcc::wfopen(utf8ToPath(srcPath).wstring().c_str(), L"rb");
    if (!f) { lua_pushnil(L); lua_pushfstring(L, "cannot open %s", srcPath); return 2; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::string buf(sz > 0 ? (size_t)sz : 0, '\0');
    size_t rd = sz > 0 ? fread(&buf[0], 1, (size_t)sz, f) : 0;
    fclose(f);
    buf.resize(rd);
    // chunkname 带 '@'(文件语义; 与扩展加载一致)
    std::string chunk = std::string("@") + srcPath;
    if (luaL_loadbuffer(L, buf.data(), buf.size(), chunk.c_str()) != 0) {
        const char* e = lua_tostring(L, -1);
        lua_pushnil(L);
        lua_pushstring(L, e ? e : "load failed");
        return 2;
    }
    // string.dump(f, strip) → 字节码 string(沙箱未禁用; C 侧直接调用)
    lua_getglobal(L, "string");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 2);
        lua_pushnil(L); lua_pushstring(L, "string table missing");
        return 2;
    }
    lua_getfield(L, -1, "dump");
    lua_remove(L, -2);          // string 表
    lua_pushvalue(L, -2);       // 复制函数到顶(dump 调用栈: dump, f, strip)
    lua_pushinteger(L, strip);
    lua_call(L, 2, 1);          // → 字节码字符串
    lua_remove(L, -2);          // 原函数
    size_t blen = 0;
    const char* bc = lua_tolstring(L, -1, &blen);
    if (!bc) { lua_pushnil(L); lua_pushstring(L, "dump failed"); return 2; }
    if (dstPath) {
        if (!pluginIoAllowed(dstPath, true)) {  // v54: 字节码落盘白名单
            lua_pop(L, 1);
            lua_pushnil(L);
            lua_pushfstring(L, "compile output blocked by security policy: %s", dstPath);
            return 2;
        }
        FILE* o = fcc::wfopen(utf8ToPath(dstPath).wstring().c_str(), L"wb");
        if (!o) { lua_pop(L, 1); lua_pushnil(L); lua_pushfstring(L, "cannot write %s", dstPath); return 2; }
        fwrite(bc, 1, blen, o);
        fclose(o);
    }
    return 1;  // 字节码字符串留在栈顶
}

// ============================================================================
// v34: 扩展自注册RPC域 + --run 游戏入口
//   fcc.rpc_register(domain, handler)  — handler(op, argsTable) → resultTable
//   fcc.register_run(name, fn) / fcc.run(name) — --run <name> 命令行入口
// 桥线程模型: HTTP线程调用 → 排队lua worker串行执行(promise同步≤10s);
//   lua worker线程内fcc.rpc递归未知域 → thread_local直调(零死锁)。
// ============================================================================
static thread_local bool t_isLuaWorker = false;

struct ExtRpcJob {
    std::string domain, op, argsJson;
    std::shared_ptr<std::promise<std::string>> result;
};
static std::deque<ExtRpcJob> g_extRpcJobs;
static std::mutex g_extRpcMutex;

// v37: 同步 __FCC_EXT_RPC 当前全部域名到宿主注册表(宿主 plugin.rpc_domains
// /plugin.call 可枚举定向分发)。lua worker线程内调用(fcc.rpc_register后),
// 宿主侧注册表自带锁。key严格LUA_TSTRING(lua_next遍历中tolstring数字key
// 会原地转换破坏遍历)。
static const char* extRpcBridge(const char* domain, const char* op,
                                const char* jsonArgs);   // 定义见下方
static int l_rpc_sync_domains(lua_State* L) {
    if (!g_host || g_host->version < 37 || !g_host->rpc_register_domains)
        return 0;
    std::string csv;
    lua_getglobal(L, "__FCC_EXT_RPC");
    if (lua_istable(L, -1)) {
        lua_pushnil(L);
        while (lua_next(L, -2) != 0) {
            if (lua_type(L, -2) == LUA_TSTRING && lua_isfunction(L, -1)) {
                size_t len = 0;
                const char* s = lua_tolstring(L, -2, &len);
                if (s && len) {
                    if (!csv.empty()) csv += ",";
                    csv.append(s, len);
                }
            }
            lua_pop(L, 1);   // value; 保留key供lua_next
        }
    }
    lua_pop(L, 1);
    g_host->rpc_register_domains("lua_bridge", csv.c_str(), extRpcBridge);
    return 0;
}

// lua侧胶水: __FCC_EXT_RPC表/__fcc_ext_rpc分发/fcc.rpc_register/
// fcc.register_run/fcc.run — worker线程持锁安装一次。
// (__fcc_rpc_sync_domains为C函数, 安装胶水前lua_register注入全局)
static const char* kExtRpcLuaGlue = R"LUAGLUE(
__FCC_EXT_RPC = {}
__FCC_RUNS = {}
function __fcc_ext_rpc(domain, op, argsJson)
  local h = __FCC_EXT_RPC[domain]
  if type(h) ~= 'function' then return nil end
  local args = {}
  if type(argsJson) == 'string' and #argsJson > 2 then
    local okA, a = pcall(fcc.json_decode, argsJson)
    if okA and type(a) == 'table' then args = a end
  end
  local okR, r = pcall(h, op, args)
  if not okR then
    return '{"error":"ext rpc handler error: ' .. tostring(r) .. '"}'
  end
  if type(r) == 'string' then return r end
  local okE, j = pcall(fcc.json_encode, r)
  if not okE or type(j) ~= 'string' then
    return '{"error":"ext rpc result encode failed"}'
  end
  return j
end
function fcc.rpc_register(domain, handler)
  if type(domain) ~= 'string' or type(handler) ~= 'function' then
    error('fcc.rpc_register(domain, handler): bad args', 2)
  end
  __FCC_EXT_RPC[domain] = handler
  if __fcc_rpc_sync_domains then __fcc_rpc_sync_domains() end
  return true
end
function fcc.register_run(name, fn)
  if type(name) ~= 'string' or type(fn) ~= 'function' then
    error('fcc.register_run(name, fn): bad args', 2)
  end
  __FCC_RUNS[name] = fn
  return true
end
function fcc.run(name)
  local fn = __FCC_RUNS[name]
  if type(fn) == 'function' then
    fn()
    return { ok = true }
  end
  return { ok = false, pending = true }
end
)LUAGLUE";

// worker线程内直调(调用方必须已持g_luaRenderMutex或worker独占期);
// 返回JSON字符串, 空串=域未注册/handler缺席。
static std::string runExtRpcOnLuaLocked(const char* domain, const char* op,
                                        const char* jsonArgs) {
    if (!g_L) return "";
    int top = lua_gettop(g_L);
    lua_getglobal(g_L, "__fcc_ext_rpc");
    if (!lua_isfunction(g_L, -1)) { lua_settop(g_L, top); return ""; }
    lua_pushstring(g_L, domain);
    lua_pushstring(g_L, op);
    lua_pushstring(g_L, jsonArgs ? jsonArgs : "{}");
    std::string out;
    if (lua_pcall(g_L, 3, 1, 0) == LUA_OK) {
        if (lua_isstring(g_L, -1)) {
            size_t len = 0;
            const char* s = lua_tolstring(g_L, -1, &len);
            out.assign(s, len);
        }
    } else {
        const char* err = lua_tostring(g_L, -1);
        out = std::string("{\"error\":\"ext rpc dispatch: ") +
              (err ? err : "?") + "\"}";
        luaLog("[Lua] ext rpc dispatch error: %s", err ? err : "?");
    }
    lua_settop(g_L, top);
    return out;
}

// v34宿主桥: 未知域分发入口(HTTP线程/lua worker线程均可能调用)
static const char* extRpcBridge(const char* domain, const char* op,
                                const char* jsonArgs) {
    static thread_local std::string s_bridgeBuf;
    if (!domain || !op) return nullptr;
    if (t_isLuaWorker) {
        // worker线程内(lua任务fcc.rpc递归) — 直调避免自投递死锁
        std::lock_guard<std::recursive_timed_mutex> rlk(g_luaRenderMutex);
        s_bridgeBuf = runExtRpcOnLuaLocked(domain, op, jsonArgs);
        return s_bridgeBuf.empty() ? nullptr : s_bridgeBuf.c_str();
    }
    if (!g_L || !g_luaReady) return nullptr;
    // HTTP线程: 排队lua worker执行, 同步等待≤10s
    auto pr = std::make_shared<std::promise<std::string>>();
    auto fut = pr->get_future();
    {
        std::lock_guard<std::mutex> lk(g_extRpcMutex);
        if (g_extRpcJobs.size() >= 64) return nullptr;  // 队列上限防积压
        g_extRpcJobs.push_back({domain, op,
                                jsonArgs ? jsonArgs : "{}", pr});
    }
    g_taskQueueCV.notify_one();
    if (fut.wait_for(std::chrono::seconds(10)) != std::future_status::ready)
        return nullptr;   // 超时: 返回nullptr回落unknown domain(迟到结果丢弃)
    s_bridgeBuf = fut.get();
    return s_bridgeBuf.empty() ? nullptr : s_bridgeBuf.c_str();
}


// ---- 编程式UI动作 — 所有模式所有UI功能调用(走 ui 域) ----
// fcc.action("toggle_particle_panel") 与键盘按下该action的绑定键行为完全
// 一致(同一分发链); 完整动作清单: fcc.actions() 或 /rpc/ui/actions。

// fcc.actions() → {{name=,desc=,category=,fixed=},...} (nil=host不支持)
static int l_actions(lua_State* L) {
    if (!g_host || g_host->version < 30 || !g_host->fcc_rpc) {
        lua_pushnil(L); return 1;
    }
    const char* r = g_host->fcc_rpc("ui", "actions", "{}");
    if (!r) { lua_pushnil(L); return 1; }
    const char* p = r;
    lua_push_json_value(L, p, p + strlen(r));
    // 解包: {actions=[...],count=N} → 返回 actions 数组本身(调用更顺手)
    if (lua_istable(L, -1)) {
        lua_getfield(L, -1, "actions");
        if (lua_istable(L, -1)) { lua_remove(L, -2); return 1; }
        lua_pop(L, 1);
    }
    return 1;
}

// ui.trigger/trigger_sync 公共: 构造args→调用→提取ok/error
static bool uiActionRpc(lua_State* L, const char* op, bool sync,
                        bool& outOk) {
    const char* name = luaL_checkstring(L, 1);
    std::string args = "{\"action\":";
    json_encode_string(name, strlen(name), args);
    int timeoutMs = 500;
    if (sync && !lua_isnoneornil(L, 2)) {
        double t = luaL_checknumber(L, 2);
        if (t < 0 || t > 10000) t = 500;
        timeoutMs = (int)t;
        args += ",\"timeout_ms\":" + std::to_string(timeoutMs);
    }
    args += "}";
    outOk = false;
    const char* r = g_host->fcc_rpc("ui", op, args.c_str());
    if (!r) return false;
    // 轻量判定: 含 "\"ok\":true" 即成功(避免完整JSON解析)
    outOk = strstr(r, "\"ok\":true") != nullptr;
    return true;
}

// fcc.action(name) → ok(bool)  异步触发(主线程下一帧执行; 非阻塞)
static int l_action(lua_State* L) {
    if (!g_host || g_host->version < 30 || !g_host->fcc_rpc) {
        lua_pushboolean(L, 0); return 1;
    }
    bool ok = false;
    uiActionRpc(L, "trigger", false, ok);
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

// fcc.action_sync(name[, timeout_ms=500]) → ok(bool)  同步触发(执行完成才返回)
static int l_action_sync(lua_State* L) {
    if (!g_host || g_host->version < 30 || !g_host->fcc_rpc) {
        lua_pushboolean(L, 0); return 1;
    }
    bool ok = false;
    uiActionRpc(L, "trigger_sync", true, ok);
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

// fcc.plugins() → {{name=,description=,category=,version=,dll=,initialized=},...}
// (nil=host不支持) — 插件枚举(#9647)
static int l_plugins(lua_State* L) {
    if (!g_host || g_host->version < 30 || !g_host->fcc_rpc) {
        lua_pushnil(L); return 1;
    }
    const char* r = g_host->fcc_rpc("plugin", "list", "{}");
    if (!r) { lua_pushnil(L); return 1; }
    const char* p = r;
    lua_push_json_value(L, p, p + strlen(r));
    // 解包: {plugins=[...],count=N} → 返回 plugins 数组本身(调用更顺手)
    if (lua_istable(L, -1)) {
        lua_getfield(L, -1, "plugins");
        if (lua_istable(L, -1)) { lua_remove(L, -2); return 1; }
        lua_pop(L, 1);
    }
    return 1;
}

// fcc.plugin_rpc_domains() → {{domain=,plugin=},...} (nil=host不支持)
// — 插件注册的扩展RPC域清单("从插件获取API"的自发现; #9647)
static int l_plugin_rpc_domains(lua_State* L) {
    if (!g_host || g_host->version < 30 || !g_host->fcc_rpc) {
        lua_pushnil(L); return 1;
    }
    const char* r = g_host->fcc_rpc("plugin", "rpc_domains", "{}");
    if (!r) { lua_pushnil(L); return 1; }
    const char* p = r;
    lua_push_json_value(L, p, p + strlen(r));
    if (lua_istable(L, -1)) {
        lua_getfield(L, -1, "domains");
        if (lua_istable(L, -1)) { lua_remove(L, -2); return 1; }
        lua_pop(L, 1);
    }
    return 1;
}

// fcc.exit() → ok(bool)  主动安全退出 fcc — 复用 app/exit rpc 置
// shouldExit 标志, 主循环走正常清理路径(配置落盘/GL/DX资源回收), lua
// 线程绝不直接 ExitProcess。与 fcc.rpc('app','exit') / ui 'exit' action
// 同一退出通路。
static int l_exit(lua_State* L) {
    if (!g_host || g_host->version < 30 || !g_host->fcc_rpc) {
        lua_pushboolean(L, 0); return 1;
    }
    const char* r = g_host->fcc_rpc("app", "exit", "{}");
    lua_pushboolean(L, (r && strstr(r, "\"ok\":true")) ? 1 : 0);
    return 1;
}

// ---- Lua module table ----
static const luaL_Reg fcc_funcs[] = {
    {"config_get",l_config_get},{"config_set",l_config_set},
    {"viewer_get_scale",l_viewer_get_scale},{"viewer_set_scale",l_viewer_set_scale},
    {"viewer_set_scale_direct",l_viewer_set_scale_direct},
    {"viewer_get_offset",l_viewer_get_offset},{"viewer_set_offset",l_viewer_set_offset},
    {"viewer_set_dragging",l_viewer_set_dragging},
    {"viewer_inject_cursor",l_viewer_inject_cursor},
    {"viewer_drag_press",l_viewer_drag_press},
    {"viewer_drag_move",l_viewer_drag_move},
    {"viewer_drag_release",l_viewer_drag_release},
    {"viewer_get_rotation",l_viewer_get_rotation},{"viewer_set_rotation",l_viewer_set_rotation},
    {"viewer_get_screen_size",l_viewer_get_screen_size},{"viewer_get_image_size",l_viewer_get_image_size},
    {"viewer_get_current_source",l_viewer_get_current_source},{"viewer_navigate",l_viewer_navigate},
    {"viewer_get_base_size",l_viewer_get_base_size},{"viewer_set_base_size",l_viewer_set_base_size},
    {"viewer_get_music_fullscreen",l_viewer_get_music_fullscreen},{"viewer_set_music_fullscreen",l_viewer_set_music_fullscreen},
    {"viewer_get_is_music",l_viewer_get_is_music},
    {"get_texture_pixels",l_get_texture_pixels},{"get_original_pixels",l_get_original_pixels},
    {"upload_texture",l_upload_texture},{"free_texture",l_free_texture},
    {"set_display_override",l_set_display_override},{"clear_display_override",l_clear_display_override},
    {"is_display_overridden",l_is_display_overridden},
    {"video_play",l_video_play},{"video_pause",l_video_pause},{"video_resume",l_video_resume},
    {"video_seek",l_video_seek},{"video_position",l_video_position},{"video_duration",l_video_duration},
    {"video_set_volume",l_video_set_volume},{"video_set_speed",l_video_set_speed},{"video_get_speed",l_video_get_speed},
    {"video_set_loop",l_video_set_loop},{"video_get_loop",l_video_get_loop},
    {"video_set_paused",l_video_set_paused},{"video_is_paused",l_video_is_paused},
    {"video_frame_step",l_video_frame_step},{"video_get_frame_size",l_video_get_frame_size},
    {"video_tracks_json",l_video_tracks_json},
    {"physics_set_enabled",l_physics_set_enabled},{"physics_is_enabled",l_physics_is_enabled},
    {"physics_get_params",l_physics_get_params},{"physics_set_params",l_physics_set_params},
    {"physics_poke",l_physics_poke},{"physics_reset",l_physics_reset},
    {"physics_get_mesh_divisions",l_physics_get_mesh_divisions},{"physics_get_particle_count",l_physics_get_particle_count},
    {"physics_apply_force",l_physics_apply_force},{"physics_apply_impulse",l_physics_apply_impulse},
    {"physics_set_wind",l_physics_set_wind},{"physics_max_displacement",l_physics_max_displacement},
    {"physics_get_positions",l_physics_get_positions},{"physics_get_velocities",l_physics_get_velocities},
    {"softbody_poke",l_softbody_poke},{"softbody_reset",l_softbody_reset},{"softbody_set_enabled",l_softbody_set_enabled},
    {"show_toast",l_show_toast},
    {"ui_begin",l_ui_begin},{"ui_end",l_ui_end},{"ui_text",l_ui_text},{"ui_text_colored",l_ui_text_colored},
    {"ui_push_font",l_ui_push_font},{"ui_pop_font",l_ui_pop_font},
    {"ui_button",l_ui_button},{"ui_separator",l_ui_separator},{"ui_progress",l_ui_progress},
    {"ui_checkbox",l_ui_checkbox},{"ui_slider_float",l_ui_slider_float},{"ui_slider_int",l_ui_slider_int},
    {"ui_get_time",l_ui_get_time},{"ui_same_line",l_ui_same_line},
    {"ui_image",l_ui_image},{"ui_image_button",l_ui_image_button},
    {"ui_get_window_pos",l_ui_get_window_pos},{"ui_get_window_size",l_ui_get_window_size},
    {"ui_set_window_pos",l_ui_set_window_pos},{"ui_is_window_hovered",l_ui_is_window_hovered},
    {"ui_get_content_region_avail",l_ui_get_content_region_avail},{"ui_set_window_size",l_ui_set_window_size},
    {"log",l_log},
    {"window_set_always_on_top",l_window_set_always_on_top},{"window_set_opacity",l_window_set_opacity},
    {"window_invalidate",l_window_invalidate},
    // (#3415) 系统托盘 + 桌面快捷方式
    {"tray_show",l_tray_show},{"tray_hide",l_tray_hide},{"tray_set_icon",l_tray_set_icon},
    {"tray_is_active",l_tray_is_active},{"tray_menu_add",l_tray_menu_add},
    {"tray_menu_separator",l_tray_menu_separator},{"tray_menu_clear",l_tray_menu_clear},
    {"tray_set_hover_events",l_tray_set_hover_events},
    {"desktop_shortcut",l_desktop_shortcut},
    {"autostart_set",l_autostart_set},{"autostart_is_registered",l_autostart_is_registered},
    {"set_cursor_hidden",l_set_cursor_hidden},{"cursor_is_hidden",l_cursor_is_hidden},
    {"set_fullscreen_ui",l_set_fullscreen_ui},
    {"get_render_fbo",l_get_render_fbo},{"get_fbo_size",l_get_fbo_size},
    {"file_save_dialog",l_file_save_dialog},{"file_open_dialog",l_file_open_dialog},
    {"get_current_file_path",l_get_current_file_path},{"navigate_file",l_navigate_file},{"navigate_to",l_navigate_to},
    {"get_file_count",l_get_file_count},{"get_current_file_index",l_get_current_file_index},{"get_viewer_entries",l_get_viewer_entries},
    {"clipboard_copy_image",l_clipboard_copy_image},{"clipboard_copy_text",l_clipboard_copy_text},
    {"clipboard_copy_file",l_clipboard_copy_file},
    {"clipboard_get_text",l_clipboard_get_text},
    {"get_fcc_version",l_get_fcc_version},{"get_exe_dir",l_get_exe_dir},{"get_config_dir",l_get_config_dir},
    {"has_arg",l_has_arg},{"get_arg_value",l_get_arg_value},
    {"get_embedded_resource",l_get_embedded_resource},
    {"get_music_cover_label",l_get_music_cover_label},{"set_music_cover_label",l_set_music_cover_label},
    {"on_update",l_on_update},{"on_render",l_on_render},{"on_image_loaded",l_on_image_loaded},{"on_input",l_on_input},
    {"callbacks_drop",l_callbacks_drop},
    {"upscale_nearest",l_upscale_nearest},{"upscale_bilinear",l_upscale_bilinear},
    {"http_get",l_http_get},{"http_post",l_http_post},
    // v30: async HTTP (pure-Lua coroutines + dedicated HTTP thread)
    {"http_async_start",l_http_async_start},
    {"list_dir_async_start",l_list_dir_async_start},
    {"read_file",l_read_file},{"write_file",l_write_file},{"file_exists",l_file_exists},
    {"file_stat",l_file_stat},
    {"read_music_tags",l_read_music_tags},
    {"url_encode",l_url_encode},{"base64_decode",l_base64_decode},
    {"json_decode",l_json_decode},{"json_encode",l_json_encode},
    // v8: deferred screen-space draw API
    {"draw_clear",l_draw_clear},{"draw_text",l_draw_text},
    {"draw_text_shadow",l_draw_text_shadow},{"draw_rect",l_draw_rect},
    {"image_get_rect",l_image_get_rect},{"calc_text_width",l_calc_text_width},
    // v9: image browser API
    {"decode_image",l_decode_image},{"save_image",l_save_image},
    {"list_files",l_list_files},{"get_file_path",l_get_file_path},
    {"get_file_size",l_get_file_size},{"get_file_modified",l_get_file_modified},
    {"copy_file",l_copy_file},{"move_file",l_move_file},
    {"delete_file",l_delete_file},{"create_dir",l_create_dir},
    // v10: async thumbnail pipeline
    {"request_thumbnail",l_request_thumbnail},{"poll_thumbnail",l_poll_thumbnail},
    {"thumbnail_revision",l_thumbnail_revision},
    {"free_thumbnail",l_free_thumbnail},{"drop_thumbnail",l_drop_thumbnail},
    {"shell_refresh_thumbnail",l_shell_refresh_thumbnail},
    {"grab_video_frame",l_grab_video_frame},
    // v11: ImGui layout API
    {"ui_begin_child",l_ui_begin_child},{"ui_end_child",l_ui_end_child},
    {"ui_push_style_color",l_ui_push_style_color},{"ui_pop_style_color",l_ui_pop_style_color},
    {"ui_set_cursor_pos",l_ui_set_cursor_pos},{"ui_get_cursor_pos",l_ui_get_cursor_pos},
    {"ui_calc_text_size",l_ui_calc_text_size},
    {"ui_invisible_button",l_ui_invisible_button},
    {"ui_draw_rect_filled",l_ui_draw_rect_filled},
    {"ui_draw_rect_gradient_v",l_ui_draw_rect_gradient_v},
    {"ui_get_scroll_y",l_ui_get_scroll_y},
    {"ui_input_text",l_ui_input_text},
    {"ui_set_scroll_here_y",l_ui_set_scroll_here_y},
    // v12: popup/menu/item-state
    {"ui_open_popup",l_ui_open_popup},{"ui_begin_popup",l_ui_begin_popup},
    {"ui_end_popup",l_ui_end_popup},{"ui_menu_item",l_ui_menu_item},
    {"ui_selectable",l_ui_selectable},{"ui_combo",l_ui_combo},
    {"ui_is_item_hovered",l_ui_is_item_hovered},
    {"ui_is_item_double_clicked",l_ui_is_item_double_clicked},
    // v13: style variables and context menu
    {"ui_push_style_var_float",l_ui_push_style_var_float},
    {"ui_push_style_var_vec2",l_ui_push_style_var_vec2},
    {"ui_pop_style_var",l_ui_pop_style_var},
    {"ui_set_next_item_width",l_ui_set_next_item_width},
    {"ui_begin_popup_context_item",l_ui_begin_popup_context_item},
    // v42 (#12470): 子菜单 + 文件列表排序
    {"ui_begin_menu",l_ui_begin_menu},{"ui_end_menu",l_ui_end_menu},
    {"sort_file_list",l_sort_file_list},
    {"get_file_sort_spec",l_get_file_sort_spec},
    {"ui_draw_item_checkmark",l_ui_draw_item_checkmark},
    // v14: i18n and mouse position
    {"tr",l_tr},
    {"ui_get_mouse_pos",l_ui_get_mouse_pos},
    {"ui_get_mouse_wheel",l_ui_get_mouse_wheel},
    {"ui_mouse_down",l_ui_mouse_down},
    {"ui_key_ctrl",l_ui_key_ctrl},
    {"ui_key_shift",l_ui_key_shift},   // v44: Shift键态(滚轮精细步进)
    {"get_language",l_get_language},
    {"add_translation",l_add_translation},
    // v41 (#2400): i18n自定义语种注册/任意路径加载/列表/切换
    {"add_language",l_add_language},
    {"load_language_file",l_load_language_file},
    {"languages",l_languages},
    {"set_language",l_set_language},
    {"remove_file_from_list",l_remove_file_from_list},
    {"add_file_to_list",l_add_file_to_list},
    // v29: lyrics rebuild request
    {"rebuild_lyrics",l_rebuild_lyrics},
    // menu item registration
    {"register_menu_item",l_register_menu_item},
    // keybind
    {"register_keybind",l_register_keybind},
    // v30: Env 单例访问 + 通用RPC
    {"env_get",l_env_get},{"env_set",l_env_set},
    {"env_list",l_env_list},{"env_dump",l_env_dump},
    {"rpc",l_rpc},
    {"ui_mouse",l_ui_mouse},{"ui_click",l_ui_click},   // (#2951) 编辑器键鼠注入
    {"ui_key",l_ui_key},{"ui_type",l_ui_type},         // (WndProc 同链路, 验收基础设施)
    // 插件枚举/插件RPC域清单(#9647; 调用走fcc.rpc任意域)
    {"plugins",l_plugins},{"plugin_rpc_domains",l_plugin_rpc_domains},
    // 编程式UI动作 — 所有模式所有UI功能调用(overlay/particle/fbx/env
    // 参数走 fcc.rpc 对应域)
    {"actions",l_actions},{"action",l_action},{"action_sync",l_action_sync},
    {"exit",l_exit},  // fcc.exit() 主动安全退出
    // v40: 输入状态查询(#10830) — 单键电平轮询(与events事件互补)
    {"key_down",l_key_down},      // fcc.key_down("a"|65) → bool
    {"mouse_down",l_mouse_down},  // fcc.mouse_down(0) → bool (0=L,1=M,2=R)
    // 源码 → LuaJIT 字节码(发布工具; 字节码扩展无源码可运行)
    {"compile",l_compile},
    {NULL,NULL}
};
static const luaL_Reg payFuncs[] = {
    // fcc.pay.* — 插件/扩展单独付费(extpay域桥; id缺省=调用者扩展包名)
    {"info",l_pay_info},
    {"record",l_pay_record},
    {"open_dialog",l_pay_open_dialog},
    {"declare",l_pay_declare},
    {NULL,NULL}
};
static int luaopen_fcc(lua_State* L) {
    lua_newtable(L);
    luaL_register(L, NULL, fcc_funcs);
    // fcc.pay 子模块(插件/扩展单独付费)
    lua_newtable(L);
    luaL_register(L, NULL, payFuncs);
    lua_setfield(L, -2, "pay");
    // fcc.node 子模块(引擎 Node/Entity API; refine-plan P0, host v46)
    static const luaL_Reg nodeFuncs[] = {
        {"create",     l_node_create},
        {"find",       l_node_find},
        {"info",       l_node_info},
        {"get",        l_node_get},
        {"set",        l_node_set},
        {"emit",       l_node_emit},
        {"on",         l_node_on},
        {"off",        l_node_off},
        {"destroy",    l_node_destroy},
        {"rename",     l_node_rename},
        {"tree",       l_node_tree},
        {"classes",    l_node_classes},
        {"list_props", l_node_list_props},
        {"stats",      l_node_stats},
        {NULL, NULL}
    };
    lua_newtable(L);
    luaL_register(L, NULL, nodeFuncs);
    lua_setfield(L, -2, "node");
    // fcc.events 子模块(事件总线)
    static const luaL_Reg evFuncs[] = {
        {"on", l_events_on},
        {"off", l_events_off},
        {"off_all", l_events_off_all},
        {"emit", l_events_emit},
        {"timer", l_events_timer},
        {"set_rect", l_events_set_rect},   // #10830: 动态更新capture矩形
        {"debug_key", l_events_debug_key},
        {"key_code", l_events_key_code},
        {"key_name", l_events_key_name},
        {"stats", l_events_stats},
        {NULL, NULL}
    };
    lua_newtable(L);
    luaL_register(L, NULL, evFuncs);
    lua_setfield(L, -2, "events");
    return 1;
}

// ============================================================================
// Auto-load scripts from lua/ directory
// ============================================================================
static void loadAutoScripts() {
    if (!g_host) return;
    const char* exeDir = g_host->get_exe_dir();
    if (!exeDir) return;

    std::vector<std::pair<std::string, std::string>> scriptsToLoad;

    fs::path exeDirPath = utf8ToPath(exeDir);
    fs::path scriptsListPath = exeDirPath / "scripts.txt";
    bool usedList = false;
    if (fs::exists(scriptsListPath)) {
        std::ifstream fin(scriptsListPath);
        std::string line;
        while (std::getline(fin, line)) {
            size_t s = line.find_first_not_of(" \t\r\n");
            if (s == std::string::npos) continue;
            size_t e = line.find_last_not_of(" \t\r\n");
            line = line.substr(s, e - s + 1);
            if (line.empty() || line[0] == '#') continue;
            fs::path scriptPath = utf8ToPath(line);
            if (!scriptPath.is_absolute()) scriptPath = exeDirPath / line;
            if (fs::exists(scriptPath)) {
                scriptsToLoad.push_back({pathToUtf8(scriptPath), pathToUtf8(scriptPath.filename())});
                usedList = true;
            }
        }
    }

    if (!usedList) {
        // 开发树直接运行
        // build 目录 exe 时**优先识别项目源码树 lua/** — 从 exe 目录逐级
        // 向上(≤4级)探测 <ancestor>/lua, 命中即直接加载源码脚本(改源码
        // 即热生效, 禁止任何复制副本链); 安装版(各级无源码树)自然回落
        // exe\lua 不受影响。
        fs::path scriptsDirOverride;
        {
            fs::path dir = exeDirPath;
            for (int up = 0; up < 4; up++) {
                if (!dir.has_parent_path()) break;
                dir = dir.parent_path();
                if (dir.empty() || dir == dir.root_path()) break;
                fs::path cand = dir / "lua";
                if (fs::exists(cand) && fs::is_directory(cand) &&
                    fs::exists(cand / "explorer.lua")) {
                    scriptsDirOverride = cand;
                    luaLog("[Lua] dev tree lua dir detected: %s",
                           pathToUtf8(cand).c_str());
                    break;
                }
            }
        }
        fs::path scriptsDir = exeDirPath / "lua";
        if (!scriptsDirOverride.empty()) scriptsDir = scriptsDirOverride;
        // 安装程序版 — exe 旁无 lua/ 时向主 exe 查询尾部提取的
        // 临时脚本目录(插件 DLL 不链接主 exe 符号, 走 C 导出 + GetProcAddress)
        if (!fs::exists(scriptsDir)) {
            typedef const char* (*FccSelfInstLuaDirFn)();
            auto fn = (FccSelfInstLuaDirFn)(void*)GetProcAddress(
                GetModuleHandleW(nullptr), "fccSelfInstLuaDir");
            if (fn) {
                const char* dir = fn();
                if (dir && *dir) scriptsDir = utf8ToPath(dir);
            }
        }
        if (fs::exists(scriptsDir)) {
            for (auto& entry : fs::directory_iterator(scriptsDir)) {
                if (entry.path().extension() == ".lua") {
                    // 内置脚本开关(#2059 扩展页列表勾选; scripts.txt 调试
                    // 覆盖机制正交不受此控): 键=extension_enabled:<文件名>
                    std::string fname = pathToUtf8(entry.path().filename());
                    if (g_host && g_host->config_get_bool &&
                        !g_host->config_get_bool(
                            ("extension_enabled:" + fname).c_str())) {
                        luaLog("[Lua] 内置脚本 %s 已禁用, 跳过",
                               fname.c_str());
                        continue;
                    }
                    scriptsToLoad.push_back({pathToUtf8(entry.path()), fname});
                }
            }
        }
    }

    std::sort(scriptsToLoad.begin(), scriptsToLoad.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    // ===== 扩展包目录 — <exe>/extensions/<pkg>/*.lua =====
    // 每个一级子目录=独立扩展包(目录名=包名), 包内 *.lua 按文件名排序加载。
    // 始终扫描(与 scripts.txt 调试覆盖机制正交); 排在内置脚本之后 — 扩展可
    // 依赖内置脚本注册的设施。仅 exe 同级 extensions(扩展=部署单元, 不做
    // dev-tree 向上探测; 开发期克隆到 build\Release\extensions 即热生效)。
    {
        fs::path extDir = exeDirPath / "extensions";
        std::error_code ec;
        if (fs::exists(extDir) && fs::is_directory(extDir)) {
            std::vector<std::pair<std::string, std::string>> extScripts;
            for (auto& pkg : fs::directory_iterator(extDir, ec)) {
                if (!pkg.is_directory()) continue;   // 杂散文件不当作包
                // 扩展包开关(settings 扩展页勾选框, 经宿主 config_get_bool
                // 约定键 "extension_enabled:<pkg>"; 默认启用)
                std::string pkgName = pathToUtf8(pkg.path().filename());
                // 跳过延迟删除占位目录(被占用扩展的 *.deleted 改名兜底)
                if (pkgName.size() > 8 &&
                    _stricmp(pkgName.c_str() + pkgName.size() - 8,
                             ".deleted") == 0)
                    continue;
                if (g_host && g_host->config_get_bool &&
                    !g_host->config_get_bool(
                        ("extension_enabled:" + pkgName).c_str())) {
                    luaLog("[Lua] 扩展包 %s 已禁用, 跳过", pkgName.c_str());
                    continue;
                }
                for (auto& f : fs::directory_iterator(pkg.path(), ec)) {
                    if (f.is_regular_file(ec) &&
                        f.path().extension() == ".lua") {
                        extScripts.push_back({pathToUtf8(f.path()),
                                              pathToUtf8(pkg.path().filename()) +
                                                  "/" +
                                                  pathToUtf8(f.path().filename())});
                    }
                }
            }
            std::sort(extScripts.begin(), extScripts.end(),
                      [](const auto& a, const auto& b) {
                          return a.first < b.first;
                      });
            for (auto& s : extScripts) scriptsToLoad.push_back(std::move(s));
            if (!extScripts.empty())
                luaLog("[Lua] extensions: %d script(s) from %s",
                       (int)extScripts.size(), pathToUtf8(extDir).c_str());
        }
    }

    // ===== 用户添加的本地扩展目录(#9320; Env "extensions.localDirs") =====
    // 不复制不链接: 注册绝对路径, 包名=目录 basename, 扫描其顶层 *.lua。
    // 与磁盘扩展同开关语义(extension_enabled:<pkg>); 同名时磁盘包优先。
    if (hostHasEnvApi()) {
        const char* j = g_host->env_get_json("extensions.localDirs");
        if (j && *j) {
            // 极简解析 JSON 字符串数组 ["p1","p2"](转义 \" \\)
            std::vector<std::string> dirs;
            for (const char* p = j; *p;) {
                if (*p != '"') { p++; continue; }
                std::string s;
                ++p;
                while (*p && *p != '"') {
                    if (*p == '\\' && p[1]) { s.push_back(p[1]); p += 2; continue; }
                    s.push_back(*p++);
                }
                if (*p == '"') p++;
                if (!s.empty()) dirs.push_back(std::move(s));
            }
            std::vector<std::pair<std::string, std::string>> localScripts;
            int nLocalPkgs = 0;
            for (auto& dirU8 : dirs) {
                fs::path d = utf8ToPath(dirU8);
                std::error_code ec2;
                if (!fs::is_directory(d, ec2)) continue;
                std::string pkgName = pathToUtf8(d.filename());
                if (pkgName.empty()) continue;
                if (g_host->config_get_bool &&
                    !g_host->config_get_bool(
                        ("extension_enabled:" + pkgName).c_str())) {
                    luaLog("[Lua] 本地扩展包 %s 已禁用, 跳过", pkgName.c_str());
                    continue;
                }
                nLocalPkgs++;
                for (auto& f : fs::directory_iterator(d, ec2)) {
                    if (ec2) break;
                    if (f.is_regular_file(ec2) &&
                        f.path().extension() == ".lua")
                        localScripts.push_back(
                            {pathToUtf8(f.path()),
                             pkgName + "/" + pathToUtf8(f.path().filename())});
                }
            }
            // 同名去重(磁盘包优先)
            auto hasLabel = [&](const std::string& label) {
                for (auto& s : scriptsToLoad)
                    if (s.second == label) return true;
                return false;
            };
            int added = 0;
            for (auto& s : localScripts) {
                if (hasLabel(s.second)) continue;
                scriptsToLoad.push_back(std::move(s));
                added++;
            }
            if (added > 0)
                luaLog("[Lua] local extension dirs: %d script(s) from %d dir(s)",
                       added, nLocalPkgs);
        }
    }

    // fpk 内 lua/ 与 extensions/<pkg>/*.lua(磁盘已有的不再重复)
    if (g_host->list_files) {
        auto alreadyHas = [&](const std::string& label) {
            for (auto& s : scriptsToLoad)
                if (s.second == label) return true;
            return false;
        };
        auto parseList = [](const char* json, std::vector<std::pair<std::string, bool>>& out) {
            if (!json) return;
            const char* p = json;
            while ((p = strstr(p, "\"name\":\""))) {
                p += 8;
                std::string name;
                while (*p && *p != '"') {
                    if (*p == '\\' && p[1]) { name.push_back(p[1]); p += 2; continue; }
                    name.push_back(*p++);
                }
                bool isDir = false;
                const char* q = strstr(p, "\"isDir\":");
                const char* next = strstr(p, "\"name\":\"");
                if (q && (!next || q < next))
                    isDir = strncmp(q + 8, "true", 4) == 0;
                if (!name.empty()) out.push_back({std::move(name), isDir});
                if (*p) p++;
            }
        };
        char buf[65536];
        std::vector<std::pair<std::string, bool>> ents;
        int n = g_host->list_files("lua", "*.lua", buf, sizeof(buf));
        if (n >= 0) {
            parseList(buf, ents);
            for (auto& e : ents) {
                if (e.second || alreadyHas(e.first)) continue;
                // 内置脚本开关(与磁盘 lua/ 扫描同键; #2059 扩展页列表)
                if (g_host->config_get_bool &&
                    !g_host->config_get_bool(
                        ("extension_enabled:" + e.first).c_str())) {
                    luaLog("[Lua] 内置脚本 %s 已禁用, 跳过", e.first.c_str());
                    continue;
                }
                scriptsToLoad.push_back({"lua/" + e.first, e.first});
            }
        }
        ents.clear();
        n = g_host->list_files("extensions", "*", buf, sizeof(buf));
        if (n >= 0) {
            parseList(buf, ents);
            for (auto& pkg : ents) {
                if (!pkg.second) continue;
                // 扩展包开关(与磁盘扩展同语义; fpk内置包默认启用)
                if (g_host->config_get_bool &&
                    !g_host->config_get_bool(
                        ("extension_enabled:" + pkg.first).c_str()))
                    continue;
                char b2[65536];
                std::string dir = "extensions/" + pkg.first;
                std::vector<std::pair<std::string, bool>> files;
                int n2 = g_host->list_files(dir.c_str(), "*.lua", b2, sizeof(b2));
                if (n2 < 0) continue;
                parseList(b2, files);
                for (auto& f : files) {
                    if (f.second) continue;
                    std::string label = pkg.first + "/" + f.first;
                    if (alreadyHas(label)) continue;
                    scriptsToLoad.push_back({dir + "/" + f.first, label});
                }
            }
        }
    }

    // 发布已加载扩展包清单到 Env "lua.extensions"(JSON数组字符串):
    // 设置扩展页"运行中"状态、诊断与三方API(插件env_get_json/Lua fcc.env_get/
    // debug-server GET /env)同源查询 — 标签含'/'即扩展包("pkg/file.lua"),
    // 纯文件名=内置 lua/ 脚本(#2059 扩展页内置扩展列表同源)。仅v30+宿主。
    if (g_host && g_host->version >= 30 && g_host->env_set_json) {
        std::set<std::string> pkgs;
        for (auto& s : scriptsToLoad) {
            size_t p = s.second.find('/');
            if (p != std::string::npos && p > 0)
                pkgs.insert(s.second.substr(0, p));
            else if (!s.second.empty())
                pkgs.insert(s.second);  // 纯文件名=内置lua脚本
        }
        std::string jsonArr = "[";
        bool first = true;
        for (auto& p : pkgs) {
            if (!first) jsonArr += ",";
            first = false;
            // 目录名做最小JSON转义(反斜杠/引号)
            std::string esc;
            for (char c : p) {
                if (c == '\\' || c == '"') esc += '\\';
                esc += c;
            }
            jsonArr += "\"" + esc + "\"";
        }
        jsonArr += "]";
        g_host->env_set_json("lua.extensions", jsonArr.c_str());
        // 纯文件名项(内置lua脚本)附路径映射(文件名→真实加载路径) —
        // 设置扩展页勾选热装卸按此精确清场(#2059)
        std::string pathsJson = "{";
        bool pfirst = true;
        for (auto& s : scriptsToLoad) {
            size_t p = s.second.find('/');
            if (p != std::string::npos || s.second.empty() ||
                s.second.size() < 5 ||
                _stricmp(s.second.c_str() + s.second.size() - 4, ".lua") != 0)
                continue;
            if (!pfirst) pathsJson += ",";
            pfirst = false;
            std::string kesc, vesc;
            for (char c : s.second) {
                if (c == '\\' || c == '"') kesc.push_back('\\');
                kesc.push_back(c);
            }
            for (char c : s.first) {
                if (c == '\\' || c == '"') vesc.push_back('\\');
                vesc.push_back(c);
            }
            pathsJson += "\"" + kesc + "\":\"" + vesc + "\"";
        }
        pathsJson += "}";
        g_host->env_set_json("lua.scriptPaths", pathsJson.c_str());
    }

    for (auto& [path, name] : scriptsToLoad) {
        // P7: 脚本头部 `-- fcc-api: >=N [<=M]` 版本声明校验（可选声明；
        // 不满足 → 跳过加载 + 日志警告，不弹窗）。宿主版本 = compat::kLuaApiVersion
        // （Env app.luaApiVersion 同源）。声明解析/判定为 compat.cpp 纯函数
        // （tests/compat 覆盖）；头部区 = 首个非注释非空行之前。
        {
            std::string head;
            fs::path hp = utf8ToPath(path);
            FILE* hf = nullptr;
#ifdef _WIN32
            hf = fcc::wfopen(hp.wstring().c_str(), L"rb");
#else
            hf = fcc::fileOpen(path.c_str(), "rb");
#endif
            if (hf) {
                char hb[4096];
                size_t hn = fread(hb, 1, sizeof(hb), hf);
                head.assign(hb, hn);
                fclose(hf);
            } else {
                std::string all;
                if (hostVfsRead(path.c_str(), all) && !all.empty())
                    head = all.substr(0, all.size() > 4096 ? 4096 : all.size());
            }
            if (!head.empty()) {
                compat::LuaApiDecl decl = compat::parseLuaApiDecl(head);
                if (decl.malformed)
                    luaLog("[Lua] 警告: %s 头部 fcc-api 声明格式无法解析, 按未声明加载",
                           name.c_str());
                else if (!compat::luaApiSatisfied(decl, compat::kLuaApiVersion)) {
                    luaLog("[Lua] 跳过 %s: 声明 fcc-api: >=%d%s%s 但宿主 API 版本=%d "
                           "(升级 fcc 后可加载; 文档 docs/lua-api.md)",
                           name.c_str(), decl.minVer,
                           decl.maxVer ? " <=" : "", decl.maxVer ? std::to_string(decl.maxVer).c_str() : "",
                           compat::kLuaApiVersion);
                    continue;
                }
            }
        }
        luaLog("[Lua] Loading script: %s", name.c_str());
        // luaL_dofile uses fopen() which is ACP-only on MSVC;
        // read the file via wide path and use luaL_loadbuffer for Unicode safety.
        bool loaded = false;
#ifdef _WIN32
        {
            fs::path fp = utf8ToPath(path);
            FILE* f = fcc::wfopen(fp.wstring().c_str(), L"rb");
            if (f) {
                fseek(f, 0, SEEK_END);
                long sz = ftell(f);
                fseek(f, 0, SEEK_SET);
                if (sz > 0) {
                    std::string buf(sz, '\0');
                    size_t rd = fread(buf.data(), 1, sz, f);
                    buf.resize(rd);
                    // chunkname 必须 "@" 前缀 — Lua语义中 source="@path"
                    // 表示文件来源; 无@时脚本内 debug.getinfo(1,"S").source:sub(2)
                    // (社区标准取文件路径惯用法)会砍掉路径首字符 → 脚本自监控
                    // 热重载(watchdog fileSig)全部静默失效。
                    std::string chunk = "@" + path;
                    int r = luaL_loadbuffer(g_L, buf.data(), buf.size(), chunk.c_str());
                    if (r == LUA_OK) r = lua_pcall(g_L, 0, LUA_MULTRET, 0);
                    if (r != LUA_OK) {
                        const char* err = lua_tostring(g_L, -1);
                        luaLog("[Lua] Error loading %s: %s", name.c_str(), err ? err : "(unknown)");
                    }
                    loaded = (r == LUA_OK);
                }
                fclose(f);
            }
        }
#endif
        if (!loaded) {
            std::string buf;
            if (hostVfsRead(path.c_str(), buf) && !buf.empty()) {
                std::string chunk = "@" + path;
                int r = luaL_loadbuffer(g_L, buf.data(), buf.size(), chunk.c_str());
                if (r == LUA_OK) r = lua_pcall(g_L, 0, LUA_MULTRET, 0);
                if (r != LUA_OK) {
                    const char* err = lua_tostring(g_L, -1);
                    luaLog("[Lua] Error loading %s: %s", name.c_str(), err ? err : "(unknown)");
                } else {
                    loaded = true;
                }
            }
        }
        if (!loaded) {
            int r = luaL_dofile(g_L, path.c_str());
            if (r != LUA_OK) {
                const char* err = lua_tostring(g_L, -1);
                luaLog("[Lua] Error loading %s: %s", name.c_str(), err ? err : "(unknown)");
            }
        }
        lua_settop(g_L, 0);
    }
    luaLog("[Lua] Loaded %d script(s)", (int)scriptsToLoad.size());
}

// ============================================================================
// print 捕获 — GUI 进程无 stdout, print 原本丢失。
// 覆盖全局 print: 任务执行期间(worker线程)输出捕获进当前任务缓冲,
// 随任务结果一起返回(fcc_lua_exec/poll + --lua + debug-server 可见);
// 非任务上下文(on_update等回调) → 仅转发日志。
// ============================================================================
static std::string* g_curTaskPrint = nullptr;  // 仅 worker 线程读写

static int l_print_override(lua_State* L) {
    int n = lua_gettop(L);
    std::string out;
    for (int i = 1; i <= n; i++) {
        if (i > 1) out += "\t";
        if (lua_isnil(L, i)) { out += "nil"; continue; }
        if (lua_isboolean(L, i)) {           // boolean不能lua_tostring
            out += lua_toboolean(L, i) ? "true" : "false";
            continue;
        }
        const char* s = lua_tostring(L, i);  // number→字符串; table等→指针串
        if (s) out += s;
        else out += lua_typename(L, lua_type(L, i));
    }
    if (g_curTaskPrint) *g_curTaskPrint += out + "\n";
    if (g_host && g_host->log) g_host->log("[Lua print] %s", out.c_str());
    return 0;
}

// ============================================================================
// Worker thread: owns Lua state exclusively
// Processes: exec tasks, update callbacks, image-loaded callbacks
// ============================================================================
static void workerThreadFunc() {
    t_isLuaWorker = true;   // v34: 桥线程判定(worker直调/HTTP排队)
    // 启动脚本在worker起点执行 —
    // 持g_luaRenderMutex防renderDrawCallback并发访问Lua state。
    {
        std::lock_guard<std::recursive_timed_mutex> rlk(g_luaRenderMutex);
        // v37: 域清单同步C函数(胶水fcc.rpc_register调用) — 先于胶水安装
        // v34: 扩展RPC域/run入口lua胶水 — 必须在启动脚本之前执行
        // (扩展load即调fcc.rpc_register/register_run); 胶水为纯函数
        // 定义幂等, 不依赖任何脚本侧设施)
        lua_register(g_L, "__fcc_rpc_sync_domains", l_rpc_sync_domains);
        luaL_dostring(g_L, kExtRpcLuaGlue);
        // (#2613) 装载批量屏障: 启动脚本(fish.lua等重脚本逐个 set_inject,
        // 注册间隔可超 watcher 0.25s 静默窗)期间宿主拼接签名冻结 — 杜绝
        // 半注册中间态源进入编译管线(键漂移=首跑现场冷编译大核根因);
        // 收口后 watcher 以全部 hook 就绪终态重建(gen 已预编译该键)。
        // 经 fcc_rpc 宿主通路(本DLL与宿主 shader 状态隔离)。
        if (g_host && g_host->version >= 30 && g_host->fcc_rpc)
            g_host->fcc_rpc("shader", "inject_batch_begin", "{}");
        loadAutoScripts();
        if (g_host && g_host->version >= 30 && g_host->fcc_rpc)
            g_host->fcc_rpc("shader", "inject_batch_end", "{}");
    }
    // 启动脚本(含扩展包/localDirs)全部执行完毕 — gen-shader-cache 据此判定
    // "所有扩展的注入已提交", 安装期才不会漏编晚到扩展的 shader 变体。
    g_bootScriptsDone.store(true, std::memory_order_release);
    while (g_workThreadRunning.load()) {
        // --- Drain task queue ---
        std::vector<LuaTask> tasks;
        {
            std::unique_lock<std::mutex> lk(g_taskQueueMutex);
            // timer订阅存在时按下一deadline收窄等待(否则10ms)
            int waitMs = 10;
            double tdl = g_nextTimerDeadline.load(std::memory_order_relaxed);
            if (tdl > 0.0) {
                double ms = (tdl - evNowSec()) * 1000.0;
                if (ms < 1.0) ms = 1.0;
                if ((double)waitMs > ms) waitMs = (int)ms;
            }
            g_taskQueueCV.wait_for(lk, std::chrono::milliseconds(waitMs),
                [] { return !g_taskQueue.empty() || !g_workThreadRunning.load(); });
            while (!g_taskQueue.empty()) {
                tasks.push_back(std::move(g_taskQueue.front()));
                g_taskQueue.pop_front();
            }
        }
        if (!g_workThreadRunning.load()) break;

        // --- v34: 扩展RPC域任务(HTTP线程桥投递; 先于exec任务=低延迟) ---
        {
            std::vector<ExtRpcJob> extJobs;
            {
                std::lock_guard<std::mutex> lk(g_extRpcMutex);
                while (!g_extRpcJobs.empty()) {
                    extJobs.push_back(std::move(g_extRpcJobs.front()));
                    g_extRpcJobs.pop_front();
                }
            }
            for (auto& j : extJobs) {
                if (!g_L) { j.result->set_value(""); continue; }
                std::lock_guard<std::recursive_timed_mutex> rlk(g_luaRenderMutex);
                j.result->set_value(runExtRpcOnLuaLocked(
                    j.domain.c_str(), j.op.c_str(), j.argsJson.c_str()));
            }
        }

        for (auto& task : tasks) {
            if (!g_L) break;
            g_luaExecuting.store(true);   // #2103: 进入任务执行(忙碌计入)
            std::lock_guard<std::recursive_timed_mutex> rlk(g_luaRenderMutex); // Protect Lua state from render thread
            int top = lua_gettop(g_L);
            // Execute code and capture return value as string
            std::string output;
            bool ok = true;
            std::string errMsg;

            // 本任务 print 捕获缓冲(结果= print输出+返回值)
            std::string printBuf;
            g_curTaskPrint = &printBuf;

            // Wrap in a function to capture return value
            std::string wrapped = "return (function() " + task.code + " end)()";
            int r = luaL_dostring(g_L, wrapped.c_str());
            if (r != LUA_OK) {
                ok = false;
                const char* err = lua_tostring(g_L, -1);
                if (err) errMsg = err;
                luaLog("[Lua] exec error: %s", err ? err : "(unknown)");
            } else {
                // Convert return value to string
                if (lua_isstring(g_L, -1)) {
                    size_t len; const char* s = lua_tolstring(g_L, -1, &len);
                    output.assign(s, len);
                } else if (lua_isnil(g_L, -1)) {
                    output = "";
                } else if (lua_isboolean(g_L, -1)) {
                    output = lua_toboolean(g_L, -1) ? "true" : "false";
                }
            }
            g_curTaskPrint = nullptr;  // 捕获结束(后续回调 print 只走日志)
            if (!printBuf.empty()) output = printBuf + output;
            lua_settop(g_L, top);

            // Store result
            {
                std::lock_guard<std::mutex> lk(g_resultQueueMutex);
                g_resultQueue.push_back({task.id, output, ok, errMsg});
            }
            g_luaExecuting.store(false);  // #2103: 本任务执行结束(空闲)
        }

        // --- Process update callbacks (throttled) ---
        if (g_needUpdateCallback.exchange(false)) {
            // node 引擎事件 drain(fcc.node.on 订阅回调; refine-plan P0)
            nodeDrainEvents();
            if (g_L) {
                std::lock_guard<std::recursive_timed_mutex> rlk(g_luaRenderMutex); // Protect Lua state from render thread
                std::vector<int> cbs;
                {std::lock_guard<std::mutex> lk(g_callbackMutex); cbs = g_cbUpdates;}
                double t = g_pendingUpdateTime;
                for (int ref : cbs) {
                    int top = lua_gettop(g_L);
                    lua_rawgeti(g_L, LUA_REGISTRYINDEX, ref);
                    lua_pushnumber(g_L, t);
                    int r = lua_pcall(g_L, 1, 0, 0);
                    if (r != LUA_OK) {
                        const char* err = lua_tostring(g_L, -1);
                        luaLog("[Lua] on_update error: %s", err ? err : "(unknown)");
                    }
                    lua_settop(g_L, top);
                }
            }
        }

        // --- Process image loaded callbacks ---
        {
            std::tuple<std::string, int, int> evt;
            bool hasEvt = false;
            {
                std::lock_guard<std::mutex> lk(g_imageEventMutex);
                if (!g_pendingImageEvents.empty()) {
                    evt = std::move(g_pendingImageEvents.front());
                    g_pendingImageEvents.pop_front();
                    hasEvt = true;
                }
            }
            if (hasEvt && g_L) {
                std::lock_guard<std::recursive_timed_mutex> rlk(g_luaRenderMutex); // Protect Lua state from render thread
                auto& [source, w, h] = evt;
                std::vector<int> cbs;
                {std::lock_guard<std::mutex> lk(g_callbackMutex); cbs = g_cbImageLoaded;}
                for (int ref : cbs) {
                    int top = lua_gettop(g_L);
                    lua_rawgeti(g_L, LUA_REGISTRYINDEX, ref);
                    lua_pushstring(g_L, source.c_str());
                    lua_pushinteger(g_L, w);
                    lua_pushinteger(g_L, h);
                    int r = lua_pcall(g_L, 3, 0, 0);
                    if (r != LUA_OK) {
                        const char* err = lua_tostring(g_L, -1);
                        luaLog("[Lua] on_image_loaded error: %s", err ? err : "(unknown)");
                    }
                    lua_settop(g_L, top);
                }
            }
        }

        // --- Process keybind events ---
        {
            std::vector<std::string> events;
            {std::lock_guard<std::mutex> lk(g_keybindMutex);
             while (!g_keybindEvents.empty()) {
                 events.push_back(std::move(g_keybindEvents.front()));
                 g_keybindEvents.pop_front();
             }}
            for (auto& actionId : events) {
                if (!g_L) break;
                int handlerRef = -1;
                {std::lock_guard<std::mutex> lk(g_keybindHandlerMutex);
                 auto it = g_keybindHandlers.find(actionId);
                 if (it != g_keybindHandlers.end()) handlerRef = it->second;}
                if (handlerRef < 0) continue;
                std::lock_guard<std::recursive_timed_mutex> rlk(g_luaRenderMutex); // Protect Lua state from render thread
                int top = lua_gettop(g_L);
                lua_rawgeti(g_L, LUA_REGISTRYINDEX, handlerRef);
                int r = lua_pcall(g_L, 0, 0, 0);
                if (r != LUA_OK) {
                    const char* err = lua_tostring(g_L, -1);
                    luaLog("[Lua] keybind handler '%s' error: %s", actionId.c_str(), err ? err : "(unknown)");
                }
                lua_settop(g_L, top);
            }
        }

        // --- (#3415) Process tray menu click events (worker dispatch) ---
        {
            std::vector<int> clicks;
            {std::lock_guard<std::mutex> lk(g_trayClickMutex);
             while (!g_trayClickEvents.empty()) {
                 clicks.push_back(g_trayClickEvents.front());
                 g_trayClickEvents.pop_front();
             }}
            for (int itemId : clicks) {
                if (!g_L) break;
                int handlerRef = -1;
                {std::lock_guard<std::mutex> lk(g_trayHandlerMutex);
                 auto it = g_trayHandlers.find(itemId);
                 if (it != g_trayHandlers.end()) handlerRef = it->second;}
                if (handlerRef < 0) continue;
                std::lock_guard<std::recursive_timed_mutex> rlk(g_luaRenderMutex); // Protect Lua state from render thread
                int top = lua_gettop(g_L);
                lua_rawgeti(g_L, LUA_REGISTRYINDEX, handlerRef);
                lua_pushinteger(g_L, itemId);
                int r = lua_pcall(g_L, 1, 0, 0);
                if (r != LUA_OK) {
                    const char* err = lua_tostring(g_L, -1);
                    luaLog("[Lua] tray menu handler #%d error: %s", itemId, err ? err : "(unknown)");
                }
                lua_settop(g_L, top);
            }
        }

        // --- (#16625) Process tray hover enter/leave events (worker dispatch) ---
        {
            std::vector<bool> hovers;
            {std::lock_guard<std::mutex> lk(g_trayHoverMutex);
             while (!g_trayHoverEvents.empty()) {
                 hovers.push_back(g_trayHoverEvents.front());
                 g_trayHoverEvents.pop_front();
             }}
            for (bool isLeave : hovers) {
                if (!g_L) break;
                int handlerRef = LUA_NOREF;
                {std::lock_guard<std::mutex> lk(g_trayHoverMutex);
                 handlerRef = isLeave ? g_trayHoverSlot.leaveRef : g_trayHoverSlot.enterRef;}
                if (handlerRef == LUA_NOREF) continue;
                std::lock_guard<std::recursive_timed_mutex> rlk(g_luaRenderMutex); // Protect Lua state from render thread
                int top = lua_gettop(g_L);
                lua_rawgeti(g_L, LUA_REGISTRYINDEX, handlerRef);
                lua_pushboolean(g_L, isLeave ? 1 : 0);
                int r = lua_pcall(g_L, 1, 0, 0);
                if (r != LUA_OK) {
                    const char* err = lua_tostring(g_L, -1);
                    luaLog("[Lua] tray hover handler error: %s", err ? err : "(unknown)");
                }
                lua_settop(g_L, top);
            }
        }

        // --- v30: pump completed async HTTP results → resume coroutines ---
        // Runs on this worker thread under g_luaRenderMutex (Lua state is idle
        // while coroutines yield, so the render thread is never stalled by
        // long downloads).
        if (g_L) {
            std::lock_guard<std::recursive_timed_mutex> rlk(g_luaRenderMutex);
            int top = lua_gettop(g_L);
            pumpHttpResultsLocked(g_L);
            lua_settop(g_L, top);
        }

        // --- 事件总线泵: 输入队列+tick+timers ---
        if (g_L) {
            std::lock_guard<std::recursive_timed_mutex> rlk(g_luaRenderMutex);
            pumpEventBus(g_L);
        }
    }
}

// ============================================================================
// Image change detection
// ============================================================================
static std::string s_lastImageSource;
static void checkImageChanged(double curTime) {
    std::vector<int> cbs;
    {std::lock_guard<std::mutex> lk(g_callbackMutex); cbs = g_cbImageLoaded;}
    if (cbs.empty() || !g_host) return;
    const char* src = g_host->viewer_get_current_source();
    if (!src) return;
    std::string source(src);
    if (source == s_lastImageSource) return;
    s_lastImageSource = source;
    int w, h;
    g_host->viewer_get_image_size(&w, &h);
    {std::lock_guard<std::mutex> lk(g_imageEventMutex);
     g_pendingImageEvents.clear();
     g_pendingImageEvents.push_back({source, w, h});}
    g_imageEventCV.notify_one();
}

// ============================================================================
// Per-frame update — signals worker thread (never touches Lua state)
// ============================================================================
static double s_lastUpdateTime = 0;
static const double UPDATE_THROTTLE = 0.1;
static void pluginUpdate(double curTime) {
    if (!g_luaReady) return;
    // 事件总线tick: 有tick/timer订阅才通知(主线程每帧零成本门槛)
    if (g_anyTickSub.load(std::memory_order_relaxed)) {
        g_pendingTickTime = curTime;
        g_needTick.store(true);
        g_taskQueueCV.notify_one();
    }
    // Throttle update callbacks
    if (curTime - s_lastUpdateTime < UPDATE_THROTTLE) return;
    s_lastUpdateTime = curTime;
    // Signal worker thread to process on_update callbacks
    g_pendingUpdateTime = curTime;
    g_needUpdateCallback.store(true);
    g_taskQueueCV.notify_one();
}

// ============================================================================
// Plugin lifecycle
// ============================================================================
static const FccPluginApi* s_api = nullptr;
static FccPluginApi s_pluginApi;

static bool pluginInit(const FccHostApi* host) {
    g_host = host;
    if (!host) return false;
    if (g_luaReady) { host->log("[Lua] Already initialized"); return true; }

    host->log("[Lua] Initializing LuaJIT plugin");
    g_L = luaL_newstate();
    if (!g_L) { host->log("[Lua] Failed to create Lua state"); return false; }
    luaL_openlibs(g_L);
    // v54 (#3367): io/os 文件操作白名单包装(防绕过 fcc.read/write_file)
    installIoOsGuards(g_L);
    // Register fcc module as global (Lua 5.1 / LuaJIT compatible)
    luaopen_fcc(g_L);
    lua_setglobal(g_L, "fcc");
    // loadfile 回落到 fcc.read_file(含 fpk)
    luaL_dostring(g_L,
        "do local orig=loadfile\n"
        "function loadfile(filename, mode, env)\n"
        "  local fn,err=orig(filename, mode, env)\n"
        "  if fn then return fn end\n"
        "  if type(filename)~='string' or not fcc or not fcc.read_file then return fn,err end\n"
        "  local data=fcc.read_file(filename)\n"
        "  if not data then return fn,err end\n"
        "  local chunk,e=loadstring(data,'@'..filename)\n"
        "  if not chunk then return nil,e end\n"
        "  if env then setfenv(chunk, env) end\n"
        "  return chunk\n"
        "end end\n");
    // print 捕获(GUI进程无stdout — 任务结果携带print输出)
    lua_pushcfunction(g_L, l_print_override);
    lua_setglobal(g_L, "print");
    // v30: install pure-Lua async HTTP layer (fcc.async etc.)
    installAsyncBootstrap(g_L);
    g_luaReady = true;
    host->log("[Lua] LuaJIT %s ready", LUAJIT_VERSION);

    // 启动脚本(lua/+scripts.txt+extensions)在worker线程起点
    // 执行(避免阻塞主线程启动 — fish.lua等重脚本fbx解析/变体
    // 构建秒级)。worker独占Lua state语义
    // 保持: 脚本先于任务队列执行(/lua RPC见到的必是加载后状态)。

    // Register render-thread draw callback (runs on main/render thread inside ImGui frame)
    if (host->ui_register_draw && !g_drawRegistered) {
        host->ui_register_draw(renderDrawCallback, nullptr);
        g_drawRegistered = true;
        host->log("[Lua] Registered render draw callback");
    }

    // 注册输入回调(键盘/鼠标事件 → 事件总线)
    if (host->input_register) {
        // 键位图先清零(注册前完成 — 注册后主线程即刻可能回调读位图)
        for (int w = 0; w < 8; w++) {
            g_keyInterest[w].store(0, std::memory_order_relaxed);
            g_keyCaptureBits[w].store(0, std::memory_order_relaxed);
        }
        g_mouseCapButtons.store(0, std::memory_order_relaxed);
        g_wheelCap.store(0, std::memory_order_relaxed);
        host->input_register(busInputCallback, nullptr);
        host->log("[Lua] Registered input callback (event bus)");
    }

    // v37: 多插件RPC域注册(带插件名+域清单) — plugin.list/rpc_domains/call
    // 数据源; fccRpcDispatch未知域→v37注册表→v34单桥→报错。
    // 老宿主(<37)回退v34单桥注册。
    if (host->version >= 37 && host->rpc_register_domains) {
        host->rpc_register_domains("lua_bridge", "", extRpcBridge);
        host->log("[Lua] Registered ext RPC domains (v37)");
    } else if (host->version >= 34 && host->rpc_register_ext_bridge) {
        host->rpc_register_ext_bridge(extRpcBridge);
        host->log("[Lua] Registered ext RPC bridge (v34)");
    }

    // Start worker thread (owns Lua state exclusively)
    g_workThreadRunning.store(true);
    g_workThread = std::thread(workerThreadFunc);

    // v30: start dedicated async HTTP thread (pure C++, never touches Lua state)
    g_httpThreadRunning.store(true);
    g_httpThread = std::thread(httpThreadFunc);

    checkImageChanged(0.0);
    return true;
}

static void pluginShutdown() {
    if (g_host) g_host->log("[Lua] Shutting down...");
    g_shuttingDown.store(true);
    // v37/v34: 先摘RPC域注册(此后fccRpcDispatch未知域直接报错,
    // 不再排队到即将停止的worker) + 清空积压任务(残留promise被丢弃方
    // fut.wait超时自然回落); 两代接口都摘(v37路径未注册v34, 调nullptr幂等)
    if (g_host && g_host->version >= 37 && g_host->rpc_register_domains)
        g_host->rpc_register_domains("lua_bridge", "", nullptr);
    if (g_host && g_host->version >= 34 && g_host->rpc_register_ext_bridge)
        g_host->rpc_register_ext_bridge(nullptr);
    {std::lock_guard<std::mutex> lk(g_extRpcMutex); g_extRpcJobs.clear();}
    // Stop worker thread (it owns Lua state, so close after it stops)
    g_workThreadRunning.store(false);
    g_taskQueueCV.notify_all();
    g_imageEventCV.notify_all();
    if (g_workThread.joinable()) g_workThread.join();
    // v30: stop async HTTP thread (worker already stopped → no dispatch pending)
    g_httpThreadRunning.store(false);
    g_httpJobsCV.notify_all();
    if (g_httpThread.joinable()) g_httpThread.join();
    // Drop abandoned jobs/results (they will never be dispatched)
    {std::lock_guard<std::mutex> lk(g_httpJobsMutex); g_httpJobs.clear();}
    {std::lock_guard<std::mutex> lk(g_httpResultsMutex); g_httpResults.clear();}
    // Now safe to close Lua state (worker thread is stopped)
    // Clear render callbacks first so renderDrawCallback stops touching Lua
    {std::lock_guard<std::mutex> lk(g_callbackMutex); g_cbRenderUI.clear();}
    if (g_luaReady && g_L) {
        std::lock_guard<std::recursive_timed_mutex> rlk(g_luaRenderMutex);
        for (int ref : g_cbUpdates) luaL_unref(g_L, LUA_REGISTRYINDEX, ref);
        for (int ref : g_cbRenderUI) luaL_unref(g_L, LUA_REGISTRYINDEX, ref);
        for (int ref : g_cbImageLoaded) luaL_unref(g_L, LUA_REGISTRYINDEX, ref);
        for (int ref : g_cbInputs) luaL_unref(g_L, LUA_REGISTRYINDEX, ref);
        g_cbUpdates.clear(); g_cbRenderUI.clear(); g_cbImageLoaded.clear(); g_cbInputs.clear();
        g_cbUpdateSrcs.clear(); g_cbRenderUISrcs.clear(); g_cbImageLoadedSrcs.clear(); g_cbInputSrcs.clear();
        // 事件总线订阅清场
        for (auto& s : g_evSubs) luaL_unref(g_L, LUA_REGISTRYINDEX, s.ref);
        g_evSubs.clear();
        evRecomputeAtomics(0.0);
        // (#3415) 托盘菜单handler引用清场
        {std::lock_guard<std::mutex> lk(g_trayHandlerMutex);
         for (auto& kv : g_trayHandlers) luaL_unref(g_L, LUA_REGISTRYINDEX, kv.second);
         g_trayHandlers.clear();}
        // (#16625) 悬浮事件handler引用清场
        {std::lock_guard<std::mutex> lk(g_trayHoverMutex);
         if (g_trayHoverSlot.enterRef != LUA_NOREF) luaL_unref(g_L, LUA_REGISTRYINDEX, g_trayHoverSlot.enterRef);
         if (g_trayHoverSlot.leaveRef != LUA_NOREF) luaL_unref(g_L, LUA_REGISTRYINDEX, g_trayHoverSlot.leaveRef);
         g_trayHoverSlot = {LUA_NOREF, LUA_NOREF};}
        lua_close(g_L); g_L = nullptr;
    }
    g_luaReady = false;
}

static int pluginCommand(int argc, char** argv) {
    if (argc < 2) return -1;
    std::string subcmd = argv[1];
    if (subcmd != "lua") return -1;
    if (argc < 3) {
        printf("fcc lua <file.lua> [args...]\n  Run a Lua script with fcc API\n");
        return 0;
    }
    if (!g_luaReady) { fprintf(stderr, "[fcc lua] LuaJIT not initialized\n"); return 1; }
    // Enqueue script execution on worker thread and wait for result via poll
    // For command-line, read file and enqueue as task
    std::ifstream f(argv[2]);
    if (!f.is_open()) { fprintf(stderr, "[fcc lua] Cannot open %s\n", argv[2]); return 1; }
    std::string code((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    f.close();
    uint64_t taskId = g_nextTaskId.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(g_taskQueueMutex);
        g_taskQueue.push_back({code, taskId});
    }
    g_taskQueueCV.notify_one();
    // Poll for result (command-line can block)
    while (true) {
        LuaResult result;
        bool got = false;
        {
            std::lock_guard<std::mutex> lk(g_resultQueueMutex);
            if (!g_resultQueue.empty() && g_resultQueue.front().id == taskId) {
                result = std::move(g_resultQueue.front());
                g_resultQueue.pop_front();
                got = true;
            }
        }
        if (got) {
            // CLI 命令模式回显: 任务 print/返回值捕获缓冲写 stdout(UTF-8 字节,
            // 与 cliPrint 管道约定一致; fcc_cli 代理解码显示, 重定向文件得原文)
            if (!result.output.empty()) {
                HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
                if (hOut && hOut != INVALID_HANDLE_VALUE) {
                    DWORD wr = 0;
                    WriteFile(hOut, result.output.c_str(), (DWORD)result.output.size(), &wr, nullptr);
                } else {
                    fputs(result.output.c_str(), stdout);
                    fflush(stdout);
                }
            }
            if (!result.ok && !result.error.empty())
                fprintf(stderr, "[fcc lua] Error: %s\n", result.error.c_str());
            return result.ok ? 0 : 1;
        }
        Sleep(10);
    }
}

// ============================================================================
// Plugin entry point
// ============================================================================
const FccPluginApi* fcc_plugin_get_api(void) {
    if (s_api) return s_api;
    s_pluginApi.version = FCC_PLUGIN_API_VERSION;
    s_pluginApi.category = FCC_CAT_SCRIPT;
    s_pluginApi.name = "lua_bridge";
    s_pluginApi.description = "LuaJIT embedded interpreter for fcc scripting";
    s_pluginApi.init = pluginInit;
    s_pluginApi.shutdown = pluginShutdown;
    s_pluginApi.update = [](double t) { pluginUpdate(t); checkImageChanged(t); };
    s_pluginApi.funcs = nullptr;
    s_pluginApi.handle_command = pluginCommand;
    memset(s_pluginApi.reserved, 0, sizeof(s_pluginApi.reserved));
    s_api = &s_pluginApi;
    return s_api;
}

// ============================================================================
// Exported API — ASYNC EXEC + POLL RESULT
// ARCHITECTURE (MANDATORY):
//   fcc_lua_exec(code)  → enqueues task, returns task_id (>0) or -1 on error
//   fcc_lua_poll(buf, sz) → pops one result into buf, returns task_id or 0 if none
//   Main thread MUST poll, NEVER block waiting for results.
// ============================================================================

// Enqueue Lua code for async execution on worker thread.
// Returns: task_id > 0 on success, -1 on error.
// Thread-safe, non-blocking.
extern "C" __declspec(dllexport) int64_t fcc_lua_exec(const char* code) {
    if (!g_luaReady || !code || !g_L) return -1;
    if (g_shuttingDown.load()) return -1;
    uint64_t taskId = g_nextTaskId.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(g_taskQueueMutex);
        g_taskQueue.push_back({std::string(code), taskId});
    }
    g_taskQueueCV.notify_one();
    return (int64_t)taskId;
}

// Poll for a completed task result (non-blocking).
// Writes result string to buf (up to sz bytes), returns task_id or 0 if no result ready.
// If the task errored, appends "[LUA_ERROR: <msg>]" so callers can diagnose.
// Thread-safe, non-blocking.
extern "C" __declspec(dllexport) int64_t fcc_lua_poll(char* buf, int sz) {
    if (!buf || sz <= 0) return 0;
    std::lock_guard<std::mutex> lk(g_resultQueueMutex);
    if (g_resultQueue.empty()) return 0;
    LuaResult r = std::move(g_resultQueue.front());
    g_resultQueue.pop_front();
    std::string combined = r.output;
    if (!r.ok && !r.error.empty())
        combined += "[LUA_ERROR: " + r.error + "]";
    int n = (int)combined.size();
    if (n > sz - 1) n = sz - 1;
    memcpy(buf, combined.c_str(), n);
    buf[n] = 0;
    return (int64_t)r.id;
}

// 忙碌查询(#2103): worker 正执行任务 / 任务队列有未消费项时返回 >0。
// 返回 = 未消费任务数 + (正在执行?1:0)。线程安全, 非阻塞, 供宿主节流采样
// (扩展加载在飞判定 → 图片左下角"正在加载扩展..."提示)。
extern "C" __declspec(dllexport) int64_t fcc_lua_busy(void) {
    if (g_luaExecuting.load(std::memory_order_acquire)) return 1;
    std::lock_guard<std::mutex> lk(g_taskQueueMutex);
    return (int64_t)g_taskQueue.size();
}

// 启动脚本(lua/+scripts.txt+extensions/localDirs)是否已全部执行完成。
// 返回 1=完成(或插件已停用), 0=仍在执行。供 gen-shader-cache 等待扩展
// 脚本跑完再收尾注入版编译 — 任意线程调用, 非阻塞。
extern "C" __declspec(dllexport) int64_t fcc_lua_boot_done(void) {
    if (!g_workThreadRunning.load(std::memory_order_acquire)) return 1;
    return g_bootScriptsDone.load(std::memory_order_acquire) ? 1 : 0;
}

// ============================================================================
// (#15387) 语法检查导出 — .fcc 内嵌 lua 脚本编辑 UI(编辑器元数据面板)调用。
// 独立 scratch lua_State 仅编译不执行(luaL_loadstring, 零副作用), 不碰
// worker 的 g_L(LuaJIT state 线程独立, 仅调用方线程使用)。UI 线程串行调用。
// 返回: 0=语法 OK, 1=有错(errBuf="行N: 消息"), -1=不可用。
// ============================================================================
extern "C" __declspec(dllexport) int64_t fcc_lua_check_syntax(const char* code, char* errBuf, int errSize) {
    if (!code || !errBuf || errSize <= 0) return -1;
    errBuf[0] = 0;
    static std::mutex s_chkMutex;
    static lua_State* s_chkL = nullptr;      // 进程生命周期持有(几 KB, 无泄漏顾虑)
    std::lock_guard<std::mutex> lk(s_chkMutex);
    if (!s_chkL) {
        s_chkL = luaL_newstate();            // loadstring 无需 openlibs
        if (!s_chkL) return -1;
    }
    if (luaL_loadstring(s_chkL, code) == 0) { lua_pop(s_chkL, 1); return 0; }
    const char* msg = lua_tostring(s_chkL, -1);
    lua_pop(s_chkL, 1);
    std::string m = msg ? msg : "syntax error";
    // LuaJIT 格式 "[string \"chunk\"]:LINE: 消息" → 提取 "LINE: 消息"
    size_t p = m.find("]:");
    if (p != std::string::npos) {
        size_t q = p + 2, r = q;
        while (r < m.size() && m[r] >= '0' && m[r] <= '9') r++;
        if (r > q) m = m.substr(q, r - q) + ": " + m.substr(r);
    }
    strncpy_s(errBuf, errSize, m.c_str(), _TRUNCATE);
    return 1;
}
