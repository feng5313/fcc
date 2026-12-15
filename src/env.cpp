// ============================================================================
// env.cpp — 全局变量统一单例 Env 实现
//
// 字段注册范围:
//   config.*   — g_config 全字段(经 settings 的 JSON 序列化桥, 热改同面板路径)
//   viewer.*   — g_viewer 实时状态(缩放/偏移/旋转/屏幕/图片尺寸/索引/来源)
//   app.*      — 版本/构建信息/运行时长/帧号/exe目录/debug-server端口
//   particle.* — 粒子系统状态(就绪/活粒子数/容量/发射器数/atlas槽数)
//   dx11.*     — 渲染后端尺寸
// ============================================================================
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "env.h"

#include <nlohmann/json.hpp>
#include "config.h"
#include "viewer.h"
#include "settings_ui.h"  // settingsSave(节流持久化) / isContextMenuOpen(ui.contextMenuOpen #3049)
#include "input_handler.h" // anyPanelOrPopupOpen(ui.anyPanelOrPopup #3049)
#include "image_ops.h"    // setImageHidden (#12484 图片隐藏统一内核)
#include "fcc_version.h"
#include "compat.h"       // P7: kLuaApiVersion / lastConfigVersion(只读注册)
#include "log.h"
#include "particle/particle_ui.h"  // g_particleUI(particle.uiVisible)
#include "main_dispatch.h"         // mainThreadPost(UI状态写路由主线程)
#include "adaptive_quality.h"      // aq::mode/effectsDisabled (#2180 特效级别env)
#include "dyn_mode.h"              // dynmode::* (#3443 动态模式env)
#include "softbody_render.h"       // sbClothMotionActive (#3447续 dyn.sbMotionActive)
#include "media_api.h"             // #2654 media::estimatedFps()/contentFps() env键
#include "photo_editor/editor.h"   // #2678 editor::g_cursorState/isEditorActive(光标跟随env诊断)
#include "platform_time.h"         // #2678 platformGetTime(光标滞后ms)
#include "imgui.h"                 // #2678 ImGui::GetIO().MousePos(光标坐标源对照)
#include <cstdio>   // (#2354) snprintf (gpuMs键名)
#include <set>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "desktop_wallpaper.h"  // 覆盖率检测 env 注册 (#2334)
#endif

// viewer.h: extern ViewerState g_viewer;
// config.h: extern FccConfig g_config;

// main_dx11.cpp 文件级定义
extern int g_frameNo;

// 粒子系统弱链接访问器(定义在 particle_system.cpp; 判空安全)
// (命名空间定义不允许出现在函数体内 → 声明放文件作用域)
namespace particles {
bool envParticleReady();
int envParticleActive();
int envParticleCapacity();
int envParticleEmitterCount();
int envParticleAtlasCount();
} // namespace particles

// (#2354) 安装器模式标志(定义在 self_installer.cpp)与主窗口句柄
// (定义在 platform_win32.cpp) — 安装态诊断键用, 文件作用域声明。
namespace selfinst { extern bool g_installerMode; }
extern HWND g_hwnd;

namespace {
// app.uptime 基准: 首次访问 Env 时记录(≈进程启动)
int64_t qpcFreq() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
}
double uptimeSeconds(int64_t startQpc) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    int64_t freq = qpcFreq();
    if (freq <= 0) return 0.0;
    return (double)(now.QuadPart - startQpc) / (double)freq;
}
} // namespace

// ============================================================================
// 便捷值型注册实现
// g=nullptr 时 get 闭包必须置空(而非包裹空调用) — Field.get 非空但内部
// std::function 为空时, getJson 的判空检查形同虚设, 调用即抛
// bad_function_call; 该异常逃出 debug-server HTTP 线程曾致 terminate/abort
// (#2100: GET /env/weather.preset 崩进程根因)。
// ============================================================================
void Env::registerFloat(const std::string& name, std::function<double()> g,
                        std::function<void(double)> s,
                        const std::string& desc) {
    registerField(name, "float", !s,
        g ? GetFn([g](JsonRef& out) { out = g(); return true; })
          : GetFn(nullptr),
        s ? [s](const JsonRef& v) {
            if (!v.is_number()) return false;
            s(v.get<double>());
            return true;
        } : SetFn(nullptr),
        desc);
}

void Env::registerInt(const std::string& name, std::function<long long()> g,
                      std::function<void(long long)> s,
                      const std::string& desc) {
    registerField(name, "int", !s,
        g ? GetFn([g](JsonRef& out) { out = g(); return true; })
          : GetFn(nullptr),
        s ? [s](const JsonRef& v) {
            if (!v.is_number_integer()) return false;
            s(v.get<long long>());
            return true;
        } : SetFn(nullptr),
        desc);
}

void Env::registerBool(const std::string& name, std::function<bool()> g,
                       std::function<void(bool)> s,
                       const std::string& desc) {
    registerField(name, "bool", !s,
        g ? GetFn([g](JsonRef& out) { out = g(); return true; })
          : GetFn(nullptr),
        s ? [s](const JsonRef& v) {
            if (!v.is_boolean()) return false;
            s(v.get<bool>());
            return true;
        } : SetFn(nullptr),
        desc);
}

void Env::registerString(const std::string& name, std::function<std::string()> g,
                         std::function<void(const std::string&)> s,
                         const std::string& desc) {
    registerField(name, "string", !s,
        g ? GetFn([g](JsonRef& out) { out = g(); return true; })
          : GetFn(nullptr),
        s ? [s](const JsonRef& v) {
            if (!v.is_string()) return false;
            s(v.get<std::string>());
            return true;
        } : SetFn(nullptr),
        desc);
}

void Env::registerField(const std::string& name, const std::string& type,
                        bool readOnly, GetFn get, SetFn set,
                        const std::string& desc) {
    std::lock_guard<std::mutex> lk(mtx_);
    Field f;
    f.type = type;
    f.readOnly = readOnly || !set;
    f.get = get;
    f.set = f.readOnly ? SetFn(nullptr) : set;
    f.desc = desc;
    fields_[name] = std::move(f);  // 后注册覆盖(幂等)
}

// ============================================================================
// 读写入口
// ============================================================================
bool Env::exists(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mtx_);
    return fields_.find(name) != fields_.end();
}

size_t Env::fieldCount() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return fields_.size();
}

size_t Env::unregisterField(const std::string& name) {
    std::lock_guard<std::mutex> lk(mtx_);
    return fields_.erase(name);
}

size_t Env::unregisterPrefix(const std::string& prefix) {
    if (prefix.empty()) return 0;                 // 空=全清, 禁止(防误伤)
    std::lock_guard<std::mutex> lk(mtx_);
    size_t removed = 0;
    auto it = fields_.lower_bound(prefix);
    while (it != fields_.end() && it->first.compare(0, prefix.size(), prefix) == 0) {
        it = fields_.erase(it);
        ++removed;
    }
    return removed;
}

bool Env::getJson(const std::string& name, JsonRef& out) {
    Field f;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = fields_.find(name);
        if (it == fields_.end() || !it->second.get) return false;
        f = it->second;  // 拷贝闭包, 锁外调用(闭包可能读全局状态)
    }
    return f.get(out);
}

bool Env::setJson(const std::string& name, const JsonRef& v) {
    Field f;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = fields_.find(name);
        if (it == fields_.end()) return false;
        if (it->second.readOnly || !it->second.set) return false;
        f = it->second;
    }
    return f.set(v);
}

Env::JsonRef Env::listJson(const std::string& prefix) const {
    std::lock_guard<std::mutex> lk(mtx_);
    JsonRef arr = JsonRef::array();
    for (const auto& [name, f] : fields_) {
        if (!prefix.empty() && name.compare(0, prefix.size(), prefix) != 0)
            continue;
        JsonRef e;
        e["name"] = name;
        e["type"] = f.type;
        e["readOnly"] = f.readOnly;
        e["desc"] = f.desc;
        arr.push_back(std::move(e));
    }
    return arr;
}

Env::JsonRef Env::dumpJson(const std::string& prefix) const {
    // 先拷贝字段快照(锁内), 再锁外调闭包(闭包可能读全局状态/走主线程路由)
    std::vector<std::pair<std::string, Field>> snap;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (const auto& [name, f] : fields_) {
            if (!prefix.empty() && name.compare(0, prefix.size(), prefix) != 0)
                continue;
            snap.emplace_back(name, f);
        }
    }
    JsonRef obj = JsonRef::object();
    for (const auto& [name, f] : snap) {
        if (!f.get) continue;
        JsonRef v;
        try {
            if (f.get(v)) obj[name] = std::move(v);
        } catch (const std::exception& e) {
            LOGW("[env] 字段 %s get 异常(单字段跳过): %s\n", name.c_str(), e.what());
        } catch (...) {
            LOGW("[env] 字段 %s get 未知异常(单字段跳过)\n", name.c_str());
        }
    }
    return obj;
}

// ============================================================================
// 内置字段注册
// ============================================================================
void Env::initBuiltins() {
    // ---- app.* ----
    registerString("app.version", [] { return std::string(FCC_VERSION_STR); },
                   nullptr, "fcc 版本号");
    registerString("app.buildType", [] { return std::string(FCC_BUILD_TYPE); },
                   nullptr, "构建类型");
    registerString("app.buildDate",
                    [] { return std::string(FCC_BUILD_DATE) + " " + FCC_BUILD_TIME; },
                   nullptr, "编译时间");
    registerFloat("app.uptime",
                  [start = startQpc_]() mutable {
                      if (start <= 0) {
                          LARGE_INTEGER s;
                          QueryPerformanceCounter(&s);
                          start = s.QuadPart;
                      }
                      return uptimeSeconds(start);
                  },
                  nullptr, "运行时长(秒, 首次访问起计)");
    registerInt("app.frameNo", [] { return (long long)g_frameNo; }, nullptr,
                "主循环帧号");
    // (#2354) 安装态/窗口诊断 — 远程判读"窗口是否存在且可见"
    registerBool("app.installerMode", [] { return selfinst::g_installerMode; },
                 nullptr, "安装器模式(1=fcc.exe安装会话, exeDir=%TEMP%\\fcc_setup_run)");
    registerBool("win.visible", [] { return g_hwnd && IsWindowVisible(g_hwnd); },
                 nullptr, "主窗口可见(0=deferShow未触发/UPLW从未成功/已隐藏)");
    registerInt("app.debugServerPort", [this]() { return (long long)debugServerPort; },
                nullptr, "--debug-server 监听端口(0=未开启)");
    // P7 版本兼容：Lua 宿主 API 版本（脚本头 `-- fcc-api: >=N [<=M]` 校验基准）
    registerInt("app.luaApiVersion", [] { return (long long)compat::kLuaApiVersion; },
                nullptr, "Lua 宿主 API 版本(脚本头 -- fcc-api: 声明)");
    // Lua 扩展包已加载清单(JSON数组, 如 ["fish","demo"]) — lua_bridge
    // 插件启动/热重载时经 env_set_json 发布; 设置扩展页"运行中"状态与
    // 三方API(插件/Lua/debug-server)同源查询。
    {
        static std::mutex s_luaExtsMx;
        static JsonRef s_luaExts = JsonRef::array();
        registerField(
            "lua.extensions", "array", false,
            [](JsonRef& out) {
                std::lock_guard<std::mutex> lk(s_luaExtsMx);
                out = s_luaExts;
                return true;
            },
            [](const JsonRef& v) {
                if (!v.is_array()) return false;
                std::lock_guard<std::mutex> lk(s_luaExtsMx);
                s_luaExts = v;
                return true;
            },
            "已加载Lua扩展包清单(JSON数组)");
    }
    // 用户添加的本地扩展目录(JSON数组, 绝对路径; #9320): 设置页增删经
    // Env 同步给 lua 插件扫描器(启动时读, 包名=目录 basename, 扫描顶层*.lua)。
    // 持久化权威在 fcc.json(g_config.localExtensionDirs), 此处为运行期通道。
    {
        static std::mutex s_localDirsMx;
        static JsonRef s_localDirs = JsonRef::array();
        registerField(
            "extensions.localDirs", "array", false,
            [](JsonRef& out) {
                std::lock_guard<std::mutex> lk(s_localDirsMx);
                out = s_localDirs;
                return true;
            },
            [](const JsonRef& v) {
                if (!v.is_array()) return false;
                std::lock_guard<std::mutex> lk(s_localDirsMx);
                s_localDirs = v;
                return true;
            },
            "用户添加的本地扩展目录(绝对路径数组; 不复制不链接, 扫描器原生支持)");
    }
    // 内置lua脚本路径映射 {"explorer.lua":"D:\\...\\lua\\explorer.lua"} —
    // lua插件装载时发布; 设置扩展页勾选热装卸按真实加载路径清场(#2059)
    {
        static std::mutex s_luaPathsMx;
        static JsonRef s_luaPaths = JsonRef::object();
        registerField(
            "lua.scriptPaths", "object", false,
            [](JsonRef& out) {
                std::lock_guard<std::mutex> lk(s_luaPathsMx);
                out = s_luaPaths;
                return true;
            },
            [](const JsonRef& v) {
                if (!v.is_object()) return false;
                std::lock_guard<std::mutex> lk(s_luaPathsMx);
                s_luaPaths = v;
                return true;
            },
            "内置lua脚本路径映射(文件名→加载路径)");
    }
    // P7: 最近一次 fcc.json config_version 迁移结果（0=尚未执行）
    registerInt("compat.configVersion",
                [] { return (long long)compat::lastConfigVersion(); },
                nullptr, "fcc.json config_version(迁移后)");
#ifdef _WIN32
    registerString("app.exeDir", [] {
        wchar_t buf[MAX_PATH];
        if (GetModuleFileNameW(nullptr, buf, MAX_PATH) == 0) return std::string();
        std::wstring w(buf);
        size_t pos = w.find_last_of(L"\\/");
        if (pos != std::string::npos) w = w.substr(0, pos);
        int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0,
                                      nullptr, nullptr);
        if (len <= 0) return std::string();
        std::string out(len - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), len,
                            nullptr, nullptr);
        return out;
    }, nullptr, "exe 所在目录(UTF-8)");
#endif

    // ---- viewer.* (实时状态, 快照读) ----
    registerFloat("viewer.scale", [] { return (double)g_viewer.scale; },
                  [](double v) {
                      if (v < 0.0001f) v = 0.0001f;
                      g_viewer.scale = (float)v;
                  }, "当前缩放");
    registerFloat("viewer.offsetX", [] { return (double)g_viewer.offsetX; },
                  [](double v) { g_viewer.offsetX = (float)v; }, "水平偏移(像素)");
    registerFloat("viewer.offsetY", [] { return (double)g_viewer.offsetY; },
                  [](double v) { g_viewer.offsetY = (float)v; }, "垂直偏移(像素)");
    registerInt("viewer.rotation", [] { return (long long)g_viewer.rotation; },
                [](long long v) { g_viewer.rotation = (int)v; }, "旋转角度(度)");
    registerFloat("viewer.screenW", [] { return (double)g_viewer.screenW; },
                  nullptr, "屏幕宽(像素)");
    registerFloat("viewer.screenH", [] { return (double)g_viewer.screenH; },
                  nullptr, "屏幕高(像素)");
    registerInt("viewer.imageW", [] { return (long long)g_viewer.currentNaturalW; },
                nullptr, "当前图原始宽");
    registerInt("viewer.imageH", [] { return (long long)g_viewer.currentNaturalH; },
                nullptr, "当前图原始高");
    registerInt("viewer.currentIndex",
                [] { return (long long)g_viewer.images.currentIndex(); },
                nullptr, "当前图索引");
    registerInt("viewer.imageCount",
                [] { return (long long)g_viewer.images.size(); },
                nullptr, "图片列表总数");
    registerString("viewer.currentSource",
                   [] { return g_viewer.currentSource; }, nullptr,
                   "当前图来源路径");
    // 文件改名管线(#2643): 写入 path+stem 模拟对话框确认, 主循环帧头
    // processPendingRename 消费(与 rename_file 快捷键同链路, 自动化测试可达)
    registerString("viewer.pendingRenamePath",
                   [] { return g_viewer.pendingRenamePath; },
                   [](const std::string& v) { g_viewer.pendingRenamePath = v; },
                   "待改名文件路径(写=排队, 帧头消费)");
    registerString("viewer.pendingRenameStem",
                   [] { return g_viewer.pendingRenameStem; },
                   [](const std::string& v) { g_viewer.pendingRenameStem = v; },
                   "待改名新文件名主干(不含扩展名)");
    registerBool("viewer.residentMode", [] { return g_viewer.residentMode; },
                 [](bool v) { g_viewer.residentMode = v; }, "驻留模式(false=速退)");
    // 图片隐藏态(#12484) — 远程可开合; 属主线程UI状态→写经mainThreadPost路由,
    // 走统一内核setImageHidden(本图“设置”覆盖写回持久化+关闭设置类窗口+toast)
    registerBool("viewer.imageHidden", [] { return g_viewer.imageHidden; },
                 [](bool v) { fcc::mainThreadPost([v] { setImageHidden(v); }); },
                 "图片隐藏(true=图片与阴影不绘制, 仅剩信息栏作恢复入口)");
    // ---- 鼠标/画笔光标跟随诊断 (#2678风主令: 光标是否实时跟随真实鼠标) ----
    // 权威三方对照: 真实鼠标(消息泵) / ImGui已消费坐标(编辑器光标坐标源) /
    // 光标最后一次实际绘制时刻 → cursorStaleMs=画面滞后, cursorX/Y vs ioMouse=位置偏差
    registerBool("editor.active", [] { return editor::isEditorActive(); }, nullptr,
                 "图片编辑器是否激活");
    registerBool("editor.cursorActive", [] { return editor::g_cursorState.active; },
                 nullptr, "画笔/橡皮反色光标是否显示");
    registerFloat("editor.cursorX", [] { return (double)editor::g_cursorState.sx; },
                  nullptr, "光标绘制屏幕坐标X");
    registerFloat("editor.cursorY", [] { return (double)editor::g_cursorState.sy; },
                  nullptr, "光标绘制屏幕坐标Y");
    registerFloat("editor.cursorRadius", [] { return (double)editor::g_cursorState.radius; },
                  nullptr, "光标半径(屏幕像素)");
    registerFloat("editor.cursorDrawT", [] { return editor::g_cursorState.drawT; },
                  nullptr, "光标最后一次实际绘制时刻(s, platformGetTime)");
    registerFloat("editor.cursorStaleMs", [] {
        double t = editor::g_cursorState.drawT;
        return t <= 0.0 ? -1.0 : (platformGetTime() - t) * 1000.0;
    }, nullptr, "光标画面滞后毫秒(now−最后绘制时刻)");
    registerFloat("editor.cursorMoveT", [] { return editor::g_cursorState.moveT; },
                  nullptr, "光标坐标最后一次被鼠标消息更新的时刻(s)");
    registerFloat("editor.followLagMs", [] {
        // 跟手滞后: 绘制时刻 − 坐标更新时刻 (≈0 表示逐鼠标消息即画)
        double d = editor::g_cursorState.drawT, m = editor::g_cursorState.moveT;
        return (d <= 0.0 || m <= 0.0) ? -1.0 : (d - m) * 1000.0;
    }, nullptr, "光标绘制相对鼠标消息的滞后毫秒");
    registerFloat("editor.cursorDrawCount", [] {
        return (double)editor::g_cursorState.drawCount;
    }, nullptr, "光标累计绘制帧数(除以时间得上屏率)");
    registerBool("editor.cursorPainted", [] {
        return editor::g_cursorState.painted;
    }, nullptr, "反色环上次是否真正绘制到呈现目标(false=系统箭头接管, #2972)");
    registerBool("editor.canvasHover", [] {
        return editor::g_cursorState.canvasHover;
    }, nullptr, "鼠标是否悬停编辑画布区(无环时须有系统光标)");
    registerBool("editor.baseFullPending", [] {
        return editor::editorCtx().baseFullPending;
    }, nullptr, "底图全量像素是否仍在后台补齐");
    registerFloat("viewer.lastMouseX", [] { return g_viewer.lastMouseX; }, nullptr,
                  "消息泵采到的真实鼠标屏幕坐标X");
    registerFloat("viewer.lastMouseY", [] { return g_viewer.lastMouseY; }, nullptr,
                  "消息泵采到的真实鼠标屏幕坐标Y");
    registerFloat("app.ioMouseX", [] {
        if (!ImGui::GetCurrentContext()) return -1.0;
        return (double)ImGui::GetIO().MousePos.x;
    }, nullptr, "ImGui已消费的鼠标坐标X(编辑器光标坐标源, -1=无上下文)");
    registerFloat("app.ioMouseY", [] {
        if (!ImGui::GetCurrentContext()) return -1.0;
        return (double)ImGui::GetIO().MousePos.y;
    }, nullptr, "ImGui已消费的鼠标坐标Y(编辑器光标坐标源, -1=无上下文)");
    // 图片显示区域(屏幕像素, 左上原点) — 供 /screenshot 默认截取。
    // (#2957 #15089) 统一口径 viewerImageAreaScreen(编辑态=画布屏幕rect含文档画布
    // 旋转/翻转, 看图态=viewer旋转包围盒), clamp屏内
    registerField("viewer.imgRect", "json", true, [](JsonRef& out) {
        float l, t, r, b;
        if (!viewerImageAreaScreen(l, t, r, b)) { out = nullptr; return true; }
        float x1 = l, y1 = t, w = r - l, h = b - t;
        if (x1 < 0.0f) { w += x1; x1 = 0.0f; }
        if (y1 < 0.0f) { h += y1; y1 = 0.0f; }
        if (x1 + w > g_viewer.screenW)  w = g_viewer.screenW - x1;
        if (y1 + h > g_viewer.screenH)  h = g_viewer.screenH - y1;
        out = JsonRef::array({ (double)x1, (double)y1,
                               (double)(w > 0 ? w : 0), (double)(h > 0 ? h : 0) });
        return true;
    }, nullptr, "图片显示区域[左,上,宽,高]像素(编辑态含画布旋转/翻转, 截图用)");
    // ---- ui.* 弹窗/面板打开态(只读) — 右键菜单等UI响应自动化验收判据 ----
    // 旧验收只能靠截图肉眼判"菜单是否弹出", 无确定性通道; 此键直接取
    // settings_ui 的 popup 打开标志, debug-server/RPC 可断言。(#3049)
    registerBool("ui.contextMenuOpen", [] { return isContextMenuOpen(); },
                 nullptr, "看图右键菜单(##ContextMenu)是否打开");
    registerBool("ui.anyPanelOrPopup", [] { return anyPanelOrPopupOpen(); },
                 nullptr, "任一ImGui独立面板/弹窗是否打开(休眠判定同源)");

    // ---- dx11.* ----
    {
        // dx11_context.h: extern DX11Ctx g_dx11; (仅取宽高, 避免头依赖:
        // 结构体布局耦合 — 通过弱访问器; main_dx11 提供 envGetDx11Size)
        extern void envGetDx11Size(int* w, int* h);
        registerInt("dx11.width", [] {
            int w = 0, h = 0;
            envGetDx11Size(&w, &h);
            return (long long)w;
        }, nullptr, "DX11 后端宽");
        registerInt("dx11.height", [] {
            int w = 0, h = 0;
            envGetDx11Size(&w, &h);
            return (long long)h;
        }, nullptr, "DX11 后端高");
        // (#2354) 呈现链状态 — 安装器/远程判读专用: loop 高 presented=0
        // 即 GPU 队列楔死(消息泵活着画面冻结); fastRenderMode/hwndSwapChain
        // 标当前呈现路径; readbackSkips/uplwFails 持续增长=回读栅栏超时/
        // UPLW 失败在累计。弱链接访问器声明(定义在 dx11_context.cpp/
        // platform_win32.cpp/main_dx11.cpp, 避免头依赖)。
        extern double dx11GetPresentedFps();
        extern double dx11GetLoopFps();
        extern bool g_fastRenderMode;
        extern bool envGetDx11HwndSwapChain();
        extern unsigned dx11GetReadbackSkips();
        extern bool dx11FastPresentOwed();
        extern unsigned platformUplwFailCount();
        registerFloat("dx11.presentedFps",
                      [] { return dx11GetPresentedFps(); }, nullptr,
                      "真实上屏帧率(0.5s窗; swapchain=min(计数,刷新率), 快速路径=UPLW执行率)");
        // (#2354) 真实帧率交叉验证三元组: raw=钳制前Present完成计数,
        // retire=帧延迟signal退役率(pipeline消费), cap=钳制上限Hz
        extern double dx11PresentedFpsRaw();
        extern double dx11RetireFps();
        extern double dx11RefreshCapHz();
        registerFloat("dx11.presentedFpsRaw",
                      [] { return dx11PresentedFpsRaw(); }, nullptr,
                      "钳制前呈现计数(0.5s窗, swapchain路径)");
        registerFloat("dx11.retireFps",
                      [] { return dx11RetireFps(); }, nullptr,
                      "帧退役signal率(1s窗; 健康区present≤刷新率时=真实上屏率)");
        // (#2354风主#11225钦点) 拖动延迟测量链读数 — ①鼠标move(input_handler)
        // →②渲染开始(main_dx11)→③呈现完成(dx11Present)。
        // mouseToPresent=完整链(跟手性金标准), renderToPresent=渲染呈现段。
        // 拖动结束后保留末次值。
        {
            registerFloat("drag.mouseToPresentMs",
                          [] {
                              extern double g_dragMouseT;
                              extern double g_dragPresentT;
                              if (g_dragMouseT <= 0.0 || g_dragPresentT < g_dragMouseT)
                                  return 0.0;
                              return (g_dragPresentT - g_dragMouseT) * 1000.0;
                          }, nullptr,
                          "拖动跟手延迟ms(鼠标move→呈现完成完整链, 末次值)");
            registerFloat("drag.renderToPresentMs",
                          [] {
                              extern double g_dragRenderT;
                              extern double g_dragPresentT;
                              if (g_dragRenderT <= 0.0 || g_dragPresentT < g_dragRenderT)
                                  return 0.0;
                              return (g_dragPresentT - g_dragRenderT) * 1000.0;
                          }, nullptr,
                          "拖动呈现段延迟ms(渲染开始→呈现完成, 末次值)");
        }
        registerFloat("dx11.refreshCapHz",
                      [] { return dx11RefreshCapHz(); }, nullptr,
                      "DWM合成节奏上限=输出刷新率(0=未解析)");
        registerFloat("dx11.loopFps",
                      [] { return dx11GetLoopFps(); }, nullptr,
                      "主循环渲染率(1s窗) — loop高而presentedFps=0=GPU队列楔死");
        // (#2727诊断) 无限制档节流决策读数 — 进程级归属(共享日志无法区分被测实例)
        {
            extern double dx11DiagGpuSpanMs();
            extern double dx11DiagGapMinMs();
            extern double dx11DiagPresEmaMs();
            extern double dx11DiagFenceWaitAvgMs();
            extern long long dx11DiagFenceWaitN();
            extern long long dx11DiagFenceSkipN();
            registerFloat("dx11.gpuSpanMs", [] { return dx11DiagGpuSpanMs(); }, nullptr,
                          "GPU真实帧跨度ms(gpuprof timestamp 3s窗/帧)=无限制档节流权威");
            registerFloat("dx11.gapMinMs", [] { return dx11DiagGapMinMs(); }, nullptr,
                          "本帧渲染放行最小间隔ms(gpuSpan*1.15+0.2ms, 下限0.8ms)");
            registerFloat("dx11.presEmaMs", [] { return dx11DiagPresEmaMs(); }, nullptr,
                          "Present耗时EMA ms(仅真阻塞时兜底抬高间隔)");
            registerFloat("dx11.fenceWaitAvgMs", [] { return dx11DiagFenceWaitAvgMs(); }, nullptr,
                          "GPU栅栏等待均值ms(3s窗; 高=GPU消化慢于提交率=背压生效)");
            registerInt("dx11.fenceWaitN", [] { return dx11DiagFenceWaitN(); }, nullptr,
                        "栅栏等待帧数(3s窗)");
            registerInt("dx11.fenceSkipN", [] { return dx11DiagFenceSkipN(); }, nullptr,
                        "栅栏免等待帧数(3s窗; GPU空闲时省掉GetData flush开销)");
        }
        registerBool("dx11.fastRenderMode",
                     [] { return g_fastRenderMode; }, nullptr,
                     "快速渲染模式(1=特效全禁+HWND兼容链)");
        registerBool("dx11.hwndSwapChain",
                     [] { return envGetDx11HwndSwapChain(); }, nullptr,
                     "HWND交换链(1=是; 纯VM=UPLW呈现, 真iGPU门控=blt Present直呈)");
        registerInt("dx11.readbackSkips",
                    [] { return (long long)dx11GetReadbackSkips(); }, nullptr,
                    "回读栅栏超时弃帧累计(持续增长=GPU命令队列楔死)");
        registerBool("dx11.uplwOwed",
                     [] { return dx11FastPresentOwed(); }, nullptr,
                     "UPLW欠屏标志(有已变化内容未上屏; 仅纯VM快速路径)");
        registerInt("dx11.uplwFails",
                     [] { return (long long)platformUplwFailCount(); }, nullptr,
                     "UPLW呈现失败累计(hwnd/DC/尺寸失效/ULW调用失败)");
        // (#12283) 视频画面真实上屏帧率 — 信息栏视频模式数据源; 与 mpv
        // estimated-vf-fps(解码产出估计, 暂停保持旧值)对照诊断
        {
            extern double renderVideoShownFps();
            registerFloat("media.videoShownFps",
                          [] { return renderVideoShownFps(); }, nullptr,
                          "视频画面真实上屏帧率(1s窗, 暂停1.5s归零) — 信息栏视频模式显示值");
            // (#2654诊断) 解码产出估计 vs 内容标称帧率 — 与 videoShownFps 对照
            // 判读"不满帧率"是软解能力上限(如AV1 4K无硬解)还是后台抢占主线程
            registerFloat("media.mpvEstimatedFps",
                          [] { return media::estimatedFps(); }, nullptr,
                          "mpv estimated-vf-fps(解码产出估计, 含掉帧; 暂停保持旧值)");
            registerFloat("media.mpvContentFps",
                          [] { return media::contentFps(); }, nullptr,
                          "内容标称帧率(container-fps优先, 回落estimated) — 主循环节流源");
            // (#2654诊断) 帧节拍门与解码帧唤醒事件是否生效 — 判读满帧率修复路径
            extern bool videoPacingGateActive();
            extern bool videoPacingGateActive();
            registerBool("media.pacingGateActive",
                         [] { return videoPacingGateActive(); }, nullptr,
                         "视频节拍门生效中(播放期无新帧迭代不Present)");
            registerBool("media.frameWakeEvent",
                         [] { return g_viewer.isVideo && media::frameEvent() != nullptr; },
                         nullptr,
                         "解码帧发布唤醒事件可用(播放期主循环节流等它，帧一到即醒)");
            registerBool("media.framePending",
                         [] { return g_viewer.isVideo && media::hasNewFrame(); },
                         nullptr,
                         "已发布未消费的解码帧存在(主循环本轮须渲染，杜绝漏帧)");
        }
        // (#2354) 设备级死亡判读 — lastGetDataHr: 1=S_FALSE纯超时, DX错误码=
        // 设备移除类瞬败; deviceRemovedReason: 0=无设备, 0(S_OK)=活,
        // 0x887A0005=DEVICE_REMOVED, 0x8007000E=OOM移除
        extern long dx11GetLastGetDataHr();
        extern unsigned dx11DeviceRemovedReasonLive();
        registerInt("dx11.lastGetDataHr",
                     [] { return dx11GetLastGetDataHr(); }, nullptr,
                     "最近一次回读GetData错误码(1=S_FALSE纯超时; DX错误码=设备级异常)");
        registerInt("dx11.deviceRemovedReason",
                     [] { return (long long)dx11DeviceRemovedReasonLive(); },
                     nullptr,
                     "设备移除原因(S_OK=0活; 0x887A0005=已移除; 0x8007000E=OOM移除)");
        // (#2354) worker上传管线判读 — jobs长期>0不降+workerStarted=1+
        // "专属设备"日志无声 = worker线程在驱动层无应答(xin Intel铁证);
        // 门控白名单外供应商(含Intel)恒0且不入列(同步直传)。
        extern int texUploadDiagActiveJobs();
        extern bool texUploadDiagGateClosed();
        extern bool texUploadDiagWorkerStarted();
        registerInt("dx11.uploadJobs",
                    [] { return (long long)texUploadDiagActiveJobs(); }, nullptr,
                    "worker上传在飞job数(长期不降=管线卡死; 门控回退机恒0)");
        registerBool("dx11.uploadGateClosed",
                     [] { return texUploadDiagGateClosed(); }, nullptr,
                     "worker上传闸(交互期闭闸)");
        registerBool("dx11.uploadWorkerStarted",
                     [] { return texUploadDiagWorkerStarted(); }, nullptr,
                     "worker线程已启动(=1但jobs不降=驱动层无应答)");
        // (#2354/#2361) gpuDbg GPU段计时 (timestamp query 异步非阻塞; 槽表
        // 固定; -1=无数据/禁用; 逐帧瞬时值, 3s均值结构看 [GPU Prof] 日志/
        // perf rpc — 两系统职责正交: gpuDbg=段对嵌套自由, gpuprof=主链流水线)
        extern double gpuDbgMs(int);
        const char* kGpuDbgDesc[] = {
            "GPU段ms: particle_render 粒子渲染consume段(render.cpp, 嵌套含fxaa; 纯粒子=减gpuMs.1)",
            "GPU段ms: fxaa FXAA pass(render.cpp applyFxaaPass)",
            "GPU段ms: sb_solver 柔体GPU求解(Verlet+PBD+绑定投影+渲染输出)",
            "GPU段ms: water_sim 水面波纹模拟(render.cpp rippleStepSim)",
            "GPU段ms: sky_micro 天空合成(光照+ps_sky微星+上采样, =gpuprof skcomp域)",
            "GPU段ms: atmos_comp 海洋帧全段(捕获+FFT sim+海面PS+大气透视)",
            "GPU段ms: rplSim 2D水波模拟段(dx11_ripples frame内 drop批flush+union+updateSim子步循环)",
            "GPU段ms: rplRend 2D水波渲染段(applyRender扭曲pass+captureDisp缓存抓取; 含风微波烘焙)",
            "GPU段ms: sky_light ps_light场景光照pass(#2727诊断)",
            "GPU段ms: sky_sky ps_sky合成+上采样(#2727诊断)",
            "GPU段ms: holdCap hold抓帧拷贝(#2727诊断)",
            "GPU段ms: composite dx11CompositeScene出口blit(#2727诊断)",
            "GPU段ms: imgui ImGui RenderDrawData(#2727诊断)",
            "GPU段ms: ocRend 海面渲染pass(预留)",
        };
        const int kGpuDbgN = (int)(sizeof(kGpuDbgDesc) / sizeof(kGpuDbgDesc[0]));
        for (int i = 0; i < kGpuDbgN; i++) {
            char key[32];
            snprintf(key, sizeof key, "dx11.gpuMs.%d", i);
            int idx = i;
            registerFloat(key, [idx] { return gpuDbgMs(idx); }, nullptr,
                          kGpuDbgDesc[idx]);
        }
    }

    // ---- aq.* (特效级别 #2180: debug-server/Lua 实时切换) ----
    {
        registerInt("aq.mode",
            [] { return (long long)aq::mode(); },
            [](long long v) {
                int m = (int)v;
                if (m < 0 || m > 4 || aq::fxSwitchLocked()) return;
                // setMode→setSbDiv→meshHook 涉 D3D 网格重建 → 主线程路由
                // (与信息栏切换 input_handler 同路径: setMode+persist)
                fcc::mainThreadPost([m] {
                    aq::setMode(m);
                    g_config.fxQuality = m;
                    settingsSave();
                });
            },
            "特效级别 0无/1低/2中/3高/4自动 (写=主线程立即生效+持久化)");
        registerBool("aq.effectsDisabled",
                     [] { return aq::effectsDisabled(); }, nullptr,
                     "特效全禁(级别=无)");
        registerInt("aq.currentLevel",
                     [] { return (long long)aq::currentLevel(); }, nullptr,
                     "实际档位 0全开..12最低(只读)");
        registerInt("aq.installerAvgFps",
                     [] { return (long long)aq::installerAvgFps(); }, nullptr,
                     "(#3443) 安装器实测帧率均值(只读, 供动态模式默认档)");
    }

    // ---- dyn.* (动态模式 #3443: debug-server/Lua 实时切换) ----
    {
        registerInt("dyn.mode",
            [] { return (long long)dynmode::mode(); },
            [](long long v) {
                int m = (int)v;
                // setMode→settingsSave → 主线程路由(与信息栏切换同路径)
                fcc::mainThreadPost([m] { dynmode::setMode(m); });
            },
             "动态模式 0静态/1节能/2动态 (写=主线程立即生效+持久化; 静态/节能联动运行时强制vsync+隐藏FPS, 不持久化, 切动态档恢复用户FPS模式)");
        registerInt("dyn.dayNightInterval",
                     [] { return (long long)dynmode::dayNightIntervalSec(); }, nullptr,
                     "昼夜循环更新间隔秒(静态5/节能1/动态0逐帧, 只读)");
        registerInt("dyn.sbMotionActive",
                    [] { return sbClothMotionActive() ? 1 : 0; }, nullptr,
                    "(#3447续) 柔体形变活动期1/静止0 — 海洋静帧缓存冻结判据(活动期禁回放防撕裂, 只读)");
    }

    // ---- desktop.* (#2334 桌面壁纸模式窗口覆盖率/帧率分档) ----
#ifdef _WIN32
    {
        registerFloat("desktop.coverage",
                      [] { return desktopWallpaperCoverage(); },
                      [](double v) { desktopWallpaperSetCoverageOverride(v); },
                      "应用窗口对主屏覆盖率 0..1(读=轮询缓存≥1s; 写=注入模拟值驱动状态机, -1=实测)");
        registerInt("desktop.fpsCap",
                    [] { return (long long)desktopWallpaperFpsCap(); }, nullptr,
                    "覆盖率分档帧率上限 0/20/10(降档带迟滞, 只读)");
        registerBool("desktop.fullyCovered",
                     [] { return desktopWallpaperFullyCovered(); }, nullptr,
                     "全遮蔽→跳过渲染(进≥99.5%/退≤98.5%迟滞, 只读)");
    }
#endif

    // ---- particle.* (粒子系统可能尚未初始化 → 访问器自带判空) ----
    // 声明见文件顶部 namespace particles(函数内不允许命名空间定义)
    {
        registerBool("particle.ready", [] { return particles::envParticleReady(); },
                     nullptr, "粒子系统就绪");
        registerInt("particle.activeParticles",
                    [] { return (long long)particles::envParticleActive(); },
                    nullptr, "活跃粒子数");
        registerInt("particle.maxParticles",
                    [] { return (long long)particles::envParticleCapacity(); },
                    nullptr, "粒子池容量");
        registerInt("particle.emitterCount",
                    [] { return (long long)particles::envParticleEmitterCount(); },
                    nullptr, "发射器数量");
        registerInt("particle.atlasCount",
                    [] { return (long long)particles::envParticleAtlasCount(); },
                    nullptr, "纹理图集槽数");
        // 粒子面板可见性(远程调试可开合; showUI_属主线程UI状态→写经
        // mainThreadPost路由; 读为对齐bool良性)
        registerBool("particle.uiVisible",
                     [] { return particles::g_particleUI &&
                                 particles::g_particleUI->isUIVisible(); },
                     [](bool v) {
                         fcc::mainThreadPost([v] {
                             if (particles::g_particleUI)
                                 particles::g_particleUI->setUIVisible(v);
                         });
                     },
                     "粒子面板可见");
    }

    // ---- config.* (全字段动态注册: 以当前快照键位为准, 嵌套键扁平化) ----
    // fcc.json 是嵌套结构(display.preload_count / eq.balance / ...),
    // Env 扁平化为点分路径 config.<分类>.<键>;
    // get: 从 configToJson() 快照取值(实时重建快照保证最新);
    // set: 单键嵌套 patch → jsonToConfig 应用(与设置面板同一路径), 置脏持久化。
    // ⚠ 动态键映射表(键=用户数据: dll名/lua脚本名, 可含'.')不下钻拆键 —
    // 否则 "explorer.lua" 会被错拆成嵌套 explorer{lua} 导致写坏配置结构,
    // 整表注册为单一 object 字段读写。
    static const std::set<std::string> kOpaqueKeyMaps = {
        "plugins.switches", "extensions.switches"};
    {
        std::string curPath;  // 相对 config. 的点分路径
        std::function<void(const nlohmann::json&)> walk =
            [&](const nlohmann::json& node) {
                if (node.is_object() &&
                    !kOpaqueKeyMaps.count(curPath)) {
                    for (auto it = node.begin(); it != node.end(); ++it) {
                        std::string save = curPath;
                        if (!curPath.empty()) curPath += '.';
                        curPath += it.key();
                        walk(it.value());
                        curPath = save;
                    }
                    return;
                }
                // 叶子(含数组/动态键映射表) → 注册 config.<path>
                const std::string path = curPath;
                if (path.empty()) return;
                const std::string fname = "config." + path;
                // ⚠ splitPath 必须**值捕获** path — 注册进字段的闭包生命期
                // 远长于本循环作用域, 引用捕获=悬空引用(get永远nil/set乱写)
                auto splitPath = [path]() {
                    // "display.preload_count" → ["display","preload_count"]
                    std::vector<std::string> parts;
                    size_t start = 0;
                    for (size_t i = 0; i <= path.size(); i++) {
                        if (i == path.size() || path[i] == '.') {
                            parts.push_back(path.substr(start, i - start));
                            start = i + 1;
                        }
                    }
                    return parts;
                };
                registerField(
                    fname,
                    node.is_boolean() ? "bool"
                    : node.is_number_float() ? "float"
                    : node.is_number_integer() ? "int"
                    : node.is_array() ? "array"
                    : node.is_object() ? "object"  // 动态键映射表(整表)
                    : "string",
                    false,
                    [path, splitPath](JsonRef& out) {
                        // #3190 读放大修复: typed getter 直读 g_config/gp
                        // (settings_ui 表驱动, 与 configToJson 写侧同源),
                        // 消除每键全量序列化(255键~55µs)。未覆盖键
                        // (api_key加密/prompt_history/media_volume联动)
                        // 退全量快照下钻保持原语义。
                        if (envbridge::ConfigFieldToJson(path, out))
                            return true;
                        nlohmann::json s = envbridge::ConfigToJsonSnapshot();
                        nlohmann::json* cur = &s;
                        for (const auto& p : splitPath()) {
                            if (!cur->is_object() || !cur->contains(p)) return false;
                            cur = &(*cur)[p];
                        }
                        out = *cur;
                        return true;
                    },
                    [path, splitPath](const JsonRef& v) {
                        nlohmann::json patch = nlohmann::json::object();
                        nlohmann::json* leaf = &patch;
                        auto parts = splitPath();
                        for (size_t i = 0; i + 1 < parts.size(); i++) {
                            leaf = &((*leaf)[parts[i]]);  // operator[] 自动建对象
                        }
                        (*leaf)[parts.back()] = v;
                        envbridge::ApplyConfigJson(patch);
                        // 持久化(节流): 与设置面板修改一致
                        settingsSave();
                        return true;
                    },
                    "fcc.json 配置项(嵌套键扁平化)");
            };
        try {
            nlohmann::json snap = envbridge::ConfigToJsonSnapshot();
            if (snap.is_object()) walk(snap);
        } catch (...) {
            dbgPrint("[env] config.* 注册失败(快照异常)\n");
        }
    }
}

// ============================================================================
// 单例
// ============================================================================
Env& Env::instance() {
    static Env s_env;
    if (!s_env.inited_) {
        LARGE_INTEGER s;
        QueryPerformanceCounter(&s);
        s_env.startQpc_ = s.QuadPart;
        s_env.initBuiltins();
        s_env.inited_ = true;
        dbgPrint("[env] Env 单例初始化: %zu 字段\n", s_env.fields_.size());
    }
    return s_env;
}
