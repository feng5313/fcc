// ============================================================================
// fcc_rpc.cpp — #1815 通用 RPC 分发器实现
//
// 域:
//   app     — info / exit
//   env     — get / set / list / dump  (Env 单例桥)
//   particle — 见 particle_rpc.cpp 注册的回调(第二部分扩展: register_variant/
//              set_pixels/set_params/set_mesh/emitters/info/ensure_slots...)
//   fbx     — load/unload/show/pose/anim/info/get_mesh_snapshot(第二部分)
//
// 结果缓冲: thread_local — lua worker 线程与 debug-server 每连接线程互不干扰。
// ============================================================================
#define _CRT_SECURE_NO_WARNINGS
#include "fcc_rpc.h"
#include "env.h"

#include <nlohmann/json.hpp>
#include <string>

#include "viewer.h"   // g_viewer.shouldExit (app.exit 安全异步退出)
#include "i18n.h"     // #1815: app.i18n 翻译查询(trIn)
#include "log.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // GetTempPathA (app.screenshot 默认路径)
#endif

// ---- 第二部分(particle/fbx 域)在独立翻译单元注册, 保持本文件精简 ----
// 返回 true=已处理(out 填充结果); false=域不存在(由本文件回 error)
namespace fccrpc {
bool rpcParticle(const char* op, const nlohmann::json& args, nlohmann::json& out);
bool rpcFbx(const char* op, const nlohmann::json& args, nlohmann::json& out);
} // namespace fccrpc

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
        Env::JsonRef dump = Env::instance().dumpJson("app.");
        out = dump;
        out["debugServerPort"] = Env::instance().debugServerPort;
        return true;
    }
    if (!strcmp(op, "exit")) {
        // 安全异步退出: 置标志由主循环走正常清理路径(HTTP/lua 线程禁止
        // 直接 ExitProcess — 会跳过 GL/DX 资源回收与配置落盘)
        g_viewer.shouldExit = true;
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "screenshot")) {
        // #1815: 下一帧Present前回读backbuffer(含ImGui面板)→PNG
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
    if (!strcmp(op, "i18n")) {
        // #1815: 翻译查询 {key, lang?} — 验证setTranslation端到端(trIn无副作用)
        // lang省略=当前UI语言; 未注册键返回原文键
        std::string key = args.value("key", "");
        std::string lang = args.value("lang", "");
        if (key.empty()) { out["error"] = "i18n: missing 'key'"; return true; }
        std::string useLang = lang.empty() ? I18n::instance().currentLanguageCode() : lang;
        out["key"] = key;
        out["lang"] = useLang;
        out["text"] = I18n::instance().trIn(useLang, key.c_str());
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
        if (!strcmp(domain, "app"))  handled = rpcApp(op, args, out);
        else if (!strcmp(domain, "env"))  handled = rpcEnv(op, args, out);
        else if (!strcmp(domain, "particle")) handled = fccrpc::rpcParticle(op, args, out);
        else if (!strcmp(domain, "fbx")) handled = fccrpc::rpcFbx(op, args, out);
        else {
            out["error"] = std::string("unknown domain '") + domain + "'";
            handled = true;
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
    s_buf = out.dump();
    return s_buf.c_str();
}
