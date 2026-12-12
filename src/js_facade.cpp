// ============================================================================
// js_facade.cpp — 主体侧 js 门面实现
// 懒加载 plugins/fcc_js_plugin.dll → FccJsApi 转发; 插件缺失安全降级
// (见头文件注释)。与 PluginHost 扫描加载共享同一模块实例
// (LoadLibrary 引用计数; videoenc_facade 同口径)。
// ============================================================================
#include "js_facade.h"
#include "log.h"
#include "plugins/js/fcc_js_api.h"
#include "self_installer.h"  // 安装程序版插件目录钩子
#include "str_convert.h"     // fcc::utf8ToWide

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

static const FccJsApi* s_api = nullptr;
static bool s_tried = false;
static std::once_flag s_once;

static const FccJsApi* loadJsPlugin() {
#ifdef _WIN32
    wchar_t exeW[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exeW, MAX_PATH);
    fs::path exeDir = fs::path(exeW).parent_path();
    std::vector<fs::path> candidates = {
        exeDir / "plugins" / "fcc_js_plugin.dll",
        exeDir / "fcc_js_plugin.dll",
    };
    // 安装程序版: 尾部提取目录(%TEMP%\fcc_self\plugins) 纳入候选
    {
        std::string hooked = selfinst::hookPluginsDir();
        if (!hooked.empty())
            candidates.insert(candidates.begin(),
                              fs::path(fcc::utf8ToWide(hooked)) /
                                  L"plugins" / L"fcc_js_plugin.dll");
    }
    for (auto& p : candidates) {
        if (!fs::exists(p)) continue;
        HMODULE h = LoadLibraryW(p.wstring().c_str());
        if (!h) {
            dbgPrint("[js] 插件加载失败: %s (GetLastError=%lu)\n",
                     p.string().c_str(), (unsigned long)GetLastError());
            continue;
        }
        auto getApi = (const FccJsApi * (*)()) GetProcAddress(h, "fcc_js_get_api");
        if (!getApi) {
            dbgPrint("[js] 插件缺少 fcc_js_get_api 导出: %s\n",
                     p.string().c_str());
            FreeLibrary(h);
            continue;
        }
        const FccJsApi* api = getApi();
        if (!api || api->version != FCC_JS_API_VERSION) {
            dbgPrint("[js] 插件ABI版本不符(v=%u 期望=%u): %s\n",
                     api ? api->version : 0, FCC_JS_API_VERSION,
                     p.string().c_str());
            FreeLibrary(h);
            continue;
        }
        dbgPrint("[js] 插件已加载: %s (QuickJS %s)\n", p.string().c_str(),
                 api->runtime_version ? api->runtime_version() : "?");
        return api;
    }
#endif
    return nullptr;
}

static const FccJsApi* api() {
    std::call_once(s_once, [] {
        s_api = loadJsPlugin();
        s_tried = true;
        if (!s_api)
            dbgPrint("[js] fcc_js_plugin.dll 未找到 — JS功能降级"
                     "(SVG内嵌脚本不执行)\n");
    });
    return s_api;
}

namespace js {

bool available() { return api() != nullptr; }

const char* quickjsVersion() {
    const FccJsApi* a = api();
    return (a && a->runtime_version) ? a->runtime_version() : "unavailable";
}

bool setupSvgContext(const std::string& contextId,
                     const std::string& elementsJson,
                     const std::string& scripts) {
    const FccJsApi* a = api();
    return a && a->setup_context && a->setup_context(contextId.c_str(),
                                                     elementsJson.c_str(),
                                                     scripts.c_str());
}

void destroySvgContext(const std::string& contextId) {
    const FccJsApi* a = api();
    if (a && a->destroy_context) a->destroy_context(contextId.c_str());
}

void tickSvgContext(const std::string& contextId, double tSec) {
    const FccJsApi* a = api();
    if (a && a->tick) a->tick(contextId.c_str(), tSec);
}

bool dispatchSvgEvent(const std::string& contextId, const std::string& targetId,
                      const std::string& type, double x, double y,
                      int button, int detail) {
    const FccJsApi* a = api();
    return a && a->dispatch_event &&
           a->dispatch_event(contextId.c_str(), targetId.c_str(), type.c_str(),
                             x, y, button, detail);
}

std::vector<Change> drainChanges(const std::string& contextId) {
    std::vector<Change> out;
    const FccJsApi* a = api();
    if (!a || !a->poll_change) return out;
    while (true) {
        char *id = nullptr, *attr = nullptr, *val = nullptr;
        if (!a->poll_change(contextId.c_str(), &id, &attr, &val)) break;
        if (!id || !attr || !val) {   // 异常半成品: 释放已取部分, 停止
            if (a->free_str) {
                if (id) a->free_str(id);
                if (attr) a->free_str(attr);
                if (val) a->free_str(val);
            }
            break;
        }
        out.push_back({id, attr, val});
        if (a->free_str) {
            a->free_str(id);
            a->free_str(attr);
            a->free_str(val);
        }
    }
    return out;
}

int64_t eval(const std::string& contextId, const std::string& code) {
    const FccJsApi* a = api();
    return (a && a->eval) ? a->eval(contextId.c_str(), code.c_str()) : 0;
}

int64_t pollEvalResult(char* buf, int bufSize) {
    const FccJsApi* a = api();
    return (a && a->poll_eval_result) ? a->poll_eval_result(buf, bufSize) : 0;
}

} // namespace js