// ============================================================================
// particle_import.cpp — 特效编辑面板"导入"向导实现 (#2432需求2, 风主#11494)
// 架构: UI线程只做弹窗渲染与最终脚本写盘; fbx解析走独立线程
// (fbxSceneCacheLoad, 与fbx.mesh_groups RPC共用缓存); 注册执行完全
// 委托给生成的lua脚本(经hotreload::loadLuaScript装载) — 复用验证过的
// register_type/register_variant/model_to_particle + 幂等重试管线。
// 向导只管导入(风主09:38令): 预设名 + 模型多选 + 骨骼动画(无|默认);
// 材质/密度/寿命/lua脚本=特效编辑面板的事(预设携带默认值)。
// 缩放=鱼群内嵌统一基准fitLength 0.432自动; 无面数上限(max_tris=0全量)。
// 导入落点=预设列表按钮(customPresets_, hidden动态类型, 按名解析持久化)。
// ============================================================================
#include "particle_import.h"

#include <windows.h>
#include <commdlg.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../hot_reload.h"
#include "../log.h"               // dbgPrint (直调注册失败诊断)
#include "../fbx_scene_cache.h"   // fbxSceneCacheLoad(与fbx.mesh_groups共用缓存)
#include "../i18n.h"              // _(key) 六语言词条 (#11502)
#include "../viewer.h"            // g_viewer.showToast (导入完成toast, 风主令15:27)
#include "imgui.h"
#include "particle_registry.h"    // typeByName/setDensity + kSolidKeyPrefix + g_particleUI
#include "particle_ui.h"

extern void settingsSave();       // 定义在settings_ui.cpp

// i18n: _(key)键=中文原文(六语言表res/i18n已登记); 本文件沿用TR别名
#define TR(key) _(key)

// exe目录(GetModuleFileNameW自取, 避免跨TU链接歧义)
static std::string impExeDirUtf8() {
    wchar_t buf[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, buf, MAX_PATH) > 0) {
        std::wstring ws(buf);
        size_t p = ws.find_last_of(L'\\');
        if (p != std::wstring::npos) {
            std::wstring dir = ws.substr(0, p);
            int len = WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1,
                                          nullptr, 0, nullptr, nullptr);
            if (len > 1) {
                std::string out;
                out.resize(len - 1);
                WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, out.data(),
                                    len, nullptr, nullptr);
                return out;
            }
        }
    }
    return ".";
}

namespace fs = std::filesystem;

namespace particles {
namespace {

// 鱼群内嵌统一模型缩放基准 (#11494-5): m2p钦定鱼群基础mesh全长=0.432;
// 导入模型以此自动归一(向导无手填滑条)。
// #2432风主令(14:45): 默认大小40→8(扩大面板可调范围)且渲染大小不变 —
// size÷5与fitLength×5互补: 0.432*40/8 = 2.16。
constexpr float kFishBaselineFitLength = 0.432f * 40.0f / 8.0f;

// 面板密度滑条i18n标签约定 (particle_ui regPanel循环按此label匹配活接)
constexpr const char *kDensityLabel = "密度(g/cm³)";

// 导入类型默认参数 (特效编辑面板可调 — 预设携带; 向导无滑条)
constexpr float kDefDensity = 1.0f;   // 水中密度g/cm³(<1上浮 =1悬浮 >1下沉)
constexpr float kDefSize = 8.0f;      // 默认粒子大小(渲染大小与旧40基准不变)
constexpr float kDefLife = 30.0f;     // 寿命秒(30顶格=无限常驻)

struct ImportModel {
    int idx = 0;               // model_list 序号(model_to_particle参数)
    std::string name;          // 节点名(变体名默认)
    std::string tex;           // 贴图文件名(纯色组=合成键@mat<N>, 显示用color)
    int tris = 0;
    int w = 0, h = 0;
    bool skinned = false;      // 含蒙皮权重(骨骼动画可用)
    bool solid = false;        // 纯色材质组(无贴图, baseColorFactor)
    float color[4] = {0.8f, 0.8f, 0.8f, 1.0f};
    bool sel = true;
};

struct ImportClip {
    std::string name;          // 动画clip名(fbx_model FbxAnimClip::name)
    double duration = 0;
    float fps = 30;
    int frames = 0;
};

struct ImportState {
    std::mutex mtx;
    std::atomic<bool> dialogRunning{false};
    std::atomic<bool> open{false};        // 向导弹窗可见
    std::atomic<int> phase{0};            // 0=idle 1=parsing 2=ready 3=error 4=done
    std::string pathUtf8;                 // 选中的模型文件
    std::string err;
    std::vector<ImportModel> models;      // 解析结果(texture分组, 同model_list)
    std::vector<ImportClip> clips;        // 动画clip清单(骨骼动画选择器数据源)
    bool hasSkin = false;                 // 场景含蒙皮/骨骼(动画选择器门槛)
    // 骨骼动画多选掩码(bit i=clip i; 0=无动画; 最低置位=自动播放clip)
    uint64_t animSelMask = 0;
    bool mergeMesh = false;                // #2432风主令: 合并所选模型为单mesh导入
    char typeName[96] = {};               // 预设名(=注册名sanitizeIdent后)
};
ImportState s_wiz;

// ── 密度面板活接持久化: lua路径→待写值+静默时刻 (防抖1.2s热重载) ──
std::mutex s_densMtx;
std::map<std::string, std::pair<float, double>> s_densPending;  // luaPath→(rho,steadyT)

// ── 确认后待处理预设 (lua异步注册; typeByName就绪后创建预设列表按钮) ──
struct PendingPreset {
    bool active = false;
    bool added = false;
    int lifetime = 0;              // 轮询帧数(上限60s)
    std::string ident;             // lua注册类型名(sanitizeIdent; typeByName键)
    std::string presetName;        // 预设显示名
    float density = kDefDensity;
    float size = kDefSize;
    float life = kDefLife;
};
PendingPreset s_pending;

// 文件stem/类型名 → 合法类型名/脚本标识(去扩展名, 非字母数字下划线→_)
static std::string sanitizeIdent(const std::string &s) {
    std::string out;
    for (char c : s) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') || (unsigned char)c >= 0x80 || c == '_';
        out += ok ? c : '_';
    }
    if (out.empty()) out = "model";
    return out;
}

// lua长括号字符串内容消毒(嵌入]]会终止字符串)
static std::string luaSafe(const std::string &s) {
    std::string out = s;
    for (auto &c : out)
        if (c == ']') c = ')';
    return out;
}

// lua脚本目录(exe目录向上找lua/particle-papers.lua; 与热重载扫描根一致)
static fs::path luaScriptDir() {
    fs::path exe = fs::u8path(impExeDirUtf8());
    for (int up = 0; up < 5 && !exe.empty(); up++) {
        std::error_code ec;
        if (fs::exists(exe / "lua" / "particle-papers.lua", ec))
            return exe / "lua";
        if (!exe.has_parent_path()) break;
        exe = exe.parent_path();
    }
    std::error_code ec;
    fs::path d = fs::u8path(impExeDirUtf8()) / "lua";
    if (fs::exists(d, ec)) return d;
    return {};
}

// ── 场景解析线程: fbxSceneCacheLoad + texture分组清单(同model_list) + 动画 ──
static void parseThread(std::string path) {
    std::string err;
    std::vector<std::string> texDirs;
    std::string dir = fs::u8path(path).parent_path().u8string();
    if (!dir.empty()) texDirs.push_back(dir);
    auto scene = fccrpc::fbxSceneCacheLoad(path, err, &texDirs);
    std::lock_guard<std::mutex> lk(s_wiz.mtx);
    if (!scene) {
        s_wiz.err = err.empty() ? "loadFbxScene failed" : err;
        s_wiz.phase = 3;
        return;
    }
    s_wiz.models.clear();
    s_wiz.clips.clear();
    s_wiz.hasSkin = false;
    // 分组口径与 fbx.model_list / m2p groups 严格一致(#2432): 贴图组在前
    // (mesh序连续同名聚合, 序号向后兼容), 纯色材质组(无贴图)按材质聚合追加。
    auto addGroup = [&](const std::string &tn, int matIdx, const fbx::FbxMesh &m) {
        ImportModel g;
        g.idx = (int)s_wiz.models.size();
        g.tex = tn;
        g.solid = (matIdx >= 0 && tn.empty());
        if (g.solid) {
            const auto &mt = scene->materials[matIdx];
            for (int ci = 0; ci < 4; ci++) g.color[ci] = mt.baseColor[ci];
            char kb[40];
            snprintf(kb, sizeof kb, "%s%d", kSolidKeyPrefix, matIdx);
            g.tex = kb;
        } else {
            for (const auto &t : scene->textures)
                if (t.name == tn) { g.w = t.w; g.h = t.h; break; }
        }
        g.skinned = m.skinned && !m.boneIdx.empty();
        g.name = (m.node >= 0 && m.node < (int)scene->nodes.size())
                     ? scene->nodes[m.node].name
                     : tn;
        if (g.name.empty()) {
            char nb[40];
            snprintf(nb, sizeof nb, "MAT#%d", matIdx);
            g.name = nb;
        }
        s_wiz.models.push_back(std::move(g));
    };
    auto addTri = [&](ImportModel &g, const fbx::FbxMesh &m) {
        g.tris += (int)(m.vertexCount / 3);
        if (m.skinned && !m.boneIdx.empty()) s_wiz.hasSkin = true;
    };
    for (size_t i = 0; i < scene->meshes.size(); ++i) {
        const auto &m = scene->meshes[i];
        std::string tn;
        if (m.material >= 0 && m.material < (int)scene->materials.size()) {
            int ti = scene->materials[m.material].texture;
            if (ti >= 0 && ti < (int)scene->textures.size())
                tn = scene->textures[ti].name;
        }
        if (tn.empty()) continue;
        if (s_wiz.models.empty() || s_wiz.models.back().tex != tn)
            addGroup(tn, m.material, m);
        addTri(s_wiz.models.back(), m);
    }
    {
        std::map<int, size_t> solidIdx;   // 材质索引 → models下标
        for (size_t i = 0; i < scene->meshes.size(); ++i) {
            const auto &m = scene->meshes[i];
            if (m.material < 0 || m.material >= (int)scene->materials.size())
                continue;
            int ti = scene->materials[m.material].texture;
            if (ti >= 0 && ti < (int)scene->textures.size() &&
                !scene->textures[ti].name.empty())
                continue;   // 已入贴图组
            if (m.vertexCount < 3) continue;
            auto si = solidIdx.find(m.material);
            if (si == solidIdx.end()) {
                addGroup(std::string(), m.material, m);
                si = solidIdx.emplace(m.material, s_wiz.models.size() - 1).first;
            }
            addTri(s_wiz.models[si->second], m);
        }
    }
    for (const auto &a : scene->animations) {
        if (a.frameCount <= 0) continue;
        ImportClip c;
        c.name = a.name;
        c.duration = a.duration;
        c.fps = a.fps;
        c.frames = a.frameCount;
        s_wiz.clips.push_back(std::move(c));
    }
    if (s_wiz.clips.empty()) s_wiz.animSelMask = 0;   // 无clip可选→锁定无动画
    if (s_wiz.models.empty()) {
        s_wiz.err = "no textured models (model_list domain)";
        s_wiz.phase = 3;
        return;
    }
    // 默认全选(用户可改; 变体域实用上限16)
    for (size_t i = 0; i < s_wiz.models.size(); i++)
        s_wiz.models[i].sel = i < 16;
    s_wiz.phase = 2;
}

// ── 文件选择线程(GetOpenFileNameW; CoInitialize按APARTMENTTHREADED) ──
static void dialogThread() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    wchar_t szFile[MAX_PATH] = L"";
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = nullptr;
    ofn.lpstrFile = szFile;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter =
        L"3D模型 (*.fbx;*.glb;*.gltf)\0*.fbx;*.glb;*.gltf\0"
        L"FBX (*.fbx)\0*.fbx\0glTF (*.glb;*.gltf)\0*.glb;*.gltf\0"
        L"所有文件\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    bool picked = GetOpenFileNameW(&ofn) == TRUE;
    CoUninitialize();
    if (!picked) {
        s_wiz.dialogRunning = false;
        return;
    }
    int wl = WideCharToMultiByte(CP_UTF8, 0, szFile, -1, nullptr, 0, nullptr, nullptr);
    std::string path;
    if (wl > 1) {
        path.resize(wl - 1);
        WideCharToMultiByte(CP_UTF8, 0, szFile, -1, path.data(), wl, nullptr, nullptr);
    }
    if (path.empty()) {
        s_wiz.dialogRunning = false;
        return;
    }
    std::string stem = fs::u8path(path).stem().u8string();
    {
        std::lock_guard<std::mutex> lk(s_wiz.mtx);
        s_wiz.pathUtf8 = path;
        s_wiz.err.clear();
        snprintf(s_wiz.typeName, sizeof(s_wiz.typeName), "%s", stem.c_str());
        s_wiz.phase = 1;
    }
    s_wiz.open = true;
    std::thread(parseThread, path).detach();
    s_wiz.dialogRunning = false;
}

// ── #2432风主令16:04: 导入=C++直调注册管线(不生成lua); lua指定归面板 ──
// 持久化: exe旁particle-imports.json (启动重放; 旧lua导入记录不受影响)
struct ImportRecord {
    std::string ident;         // 注册名(sanitizeIdent)
    std::string presetName;    // 预设显示名
    std::string path;          // 模型文件路径
    float density = kDefDensity;
    bool merge = false;                      // 合并为单mesh(跨组图集)
    std::vector<std::pair<int, std::string>> items;  // (model序号, 变体显示名)
    uint64_t animMask = 0;                   // 骨骼动画多选(合并时强制0)
    // 运行时字段(不持久化): 启动重放单次启动/预设按钮已建
    bool started = false;
    bool presetAdded = false;
};
std::vector<ImportRecord> s_imports;
std::mutex s_importsMtx;                     // JSON读写+向导线程

static fs::path importsJsonPath() {
    return fs::u8path(impExeDirUtf8()) / "particle-imports.json";
}

// 读盘填充s_imports(静默: 无文件=空表); 返回是否有条目
static bool loadImportsJson() {
    std::error_code ec;
    fs::path p = importsJsonPath();
    if (!fs::exists(p, ec)) return false;
    FILE *fp = _wfopen(p.wstring().c_str(), L"rb");
    if (!fp) return false;
    std::string content;
    {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) content.append(buf, n);
    }
    fclose(fp);
    try {
        auto j = nlohmann::json::parse(content);
        for (auto &e : j.value("imports", nlohmann::json::array())) {
            ImportRecord r;
            r.ident = e.value("ident", "");
            r.presetName = e.value("preset", "");
            r.path = e.value("path", "");
            r.density = e.value("density", kDefDensity);
            r.merge = e.value("merge", false);
            r.animMask = e.value("animMask", 0ull);
            for (auto &it : e.value("items", nlohmann::json::array()))
                r.items.push_back({it.value("model", -1),
                                   it.value("name", "")});
            if (!r.ident.empty() && !r.path.empty() && !r.items.empty())
                s_imports.push_back(std::move(r));
        }
    } catch (...) { return !s_imports.empty(); }
    return !s_imports.empty();
}

static void saveImportsJson() {
    nlohmann::json j = {{"imports", nlohmann::json::array()}};
    for (const auto &r : s_imports) {
        nlohmann::json e = {
            {"ident", r.ident},   {"preset", r.presetName},
            {"path", r.path},     {"density", r.density},
            {"merge", r.merge},   {"animMask", r.animMask},
            {"items", nlohmann::json::array()}};
        for (const auto &it : r.items)
            e["items"].push_back({{"model", it.first}, {"name", it.second}});
        j["imports"].push_back(std::move(e));
    }
    std::string s = j.dump(2);
    FILE *fp = _wfopen(importsJsonPath().wstring().c_str(), L"wb");
    if (!fp) return;
    fwrite(s.data(), 1, s.size(), fp);
    fclose(fp);
}

// C++直调注册三连(与旧lua applyOnce同序列; rpcParticle并发安全+owner
// 路由内置)。not ready类错误=可重试, 硬错误=放弃。线程: 后台工作线程。
static bool runImportRegistration(const ImportRecord &rec, std::string &err) {
    err.clear();
    nlohmann::json out;
    nlohmann::json rt = {
        {"name", rec.ident},
        {"behavior", 18},   // 18=静态mesh域(通用3D模型渲染)
        {"variants", (int)(rec.merge ? 1 : rec.items.size())},
        {"density", rec.density},
        {"size", kDefSize},
        {"hidden", true},   // 预设列表入口; 不进类型按钮区
        {"panel", nlohmann::json::array({nlohmann::json{
            {"param", "vfxA"}, {"label", kDensityLabel},
            {"min", 0.05}, {"max", 20.0},
            {"fmt", "%.2f g/cm³"}, {"default", rec.density},
            {"tip", "水中密度(浮力交互): <1上浮 =1悬浮 >1下沉; 拖动即时生效"}}})},
        {"defaults", nlohmann::json{{"life", kDefLife}, {"speed", 0}}},
        {"count", 30}, {"light_roll", 90}, {"light_pitch", 15},
        {"_caller", "importjson:" + rec.ident}};
    fccrpc::rpcParticle("register_type", rt, out);
    if (!out.value("ok", false)) {
        err = out.value("error", std::string("register_type failed"));
        return false;
    }
    int ty = out.value("type", -1);
    for (size_t i = 0; i < rec.items.size(); ++i) {
        nlohmann::json rv = {{"type", ty},
                             {"id", rec.ident + "_" + std::to_string(i + 1)},
                             {"cn", rec.items[i].second},
                             {"en", rec.items[i].second}};
        fccrpc::rpcParticle("register_variant", rv, out);
        if (!out.value("ok", false)) {
            err = out.value("error", std::string("register_variant failed"));
            return false;
        }
    }
    std::string dir = fs::u8path(rec.path).parent_path().u8string();
    nlohmann::json mtp = {
        {"path", rec.path}, {"type", ty},
        {"fitLength", kFishBaselineFitLength}, {"max_tris", 0},
        {"skeletal", rec.animMask != 0},   // 合并强制静态(调用方保证mask=0)
        {"yawQuarters", 0},
        {"tex_dirs", nlohmann::json::array({dir})},
        {"items", nlohmann::json::array()}};
    if (rec.merge) {
        mtp["merge"] = true;
        mtp["items"].push_back({{"model", rec.items[0].first}, {"variant", 0}});
        for (size_t i = 1; i < rec.items.size(); ++i)
            mtp["items"].push_back({{"model", rec.items[i].first},
                                    {"variant", (int)i}});
    } else {
        for (size_t i = 0; i < rec.items.size(); ++i)
            mtp["items"].push_back({{"model", rec.items[i].first},
                                    {"variant", (int)i}});
    }
    fccrpc::rpcParticle("model_to_particle", mtp, out);
    if (!out.value("ok", false)) {
        err = out.value("error", std::string("model_to_particle failed"));
        return false;
    }
    return true;
}

// 幂等重试环(粒子/owner未就绪=按旧lua语义0.5s重试, 上限60s)
static void importRetryLoop(ImportRecord rec) {
    std::string err;
    for (int i = 0; i < 120; ++i) {
        if (runImportRegistration(rec, err)) return;   // 成功
        bool retryable = err.find("not ready") != std::string::npos ||
                         err.find("retry") != std::string::npos ||
                         err.find("relayout") != std::string::npos;
        if (!retryable) break;
        Sleep(500);
    }
    dbgPrint("[particle_import] 直调注册失败 %s: %s\n",
             rec.ident.c_str(), err.c_str());
}

// 启动重放+预设按钮派生(向导渲染每帧驱动; 面板关闭也要跑)
static void tickImports() {
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        std::lock_guard<std::mutex> lk(s_importsMtx);
        loadImportsJson();   // 无文件=空表(静默)
    }
    bool dirty = false;
    {
        std::lock_guard<std::mutex> lk(s_importsMtx);
        for (auto &r : s_imports) {
            if (!r.started) {   // 启动重放单次launch(后台幂等重试环)
                r.started = true;
                ImportRecord copy = r;
                std::thread(importRetryLoop, copy).detach();
                continue;
            }
            if (r.presetAdded) continue;
            int ty = ParticleRegistry::instance().typeByName(r.ident);
            if (ty < 0) continue;             // 后台重试窗口内
            r.presetAdded = true;
            if (!g_particleUI) continue;
            ParticleSettings s{};             // 与旧lua流程同构(面板可调, 预设携带)
            s.selectedType = ty;
            s.selectedTypeName = r.ident;
            s.paramSize = kDefSize;
            s.paramLife = kDefLife;
            s.vfxA = r.density;
            if (g_particleUI->addImportedPreset(r.presetName.c_str(), s) >= 0)
                dirty = true;
        }
    }
    if (dirty) settingsSave();
}


// ── 密度活接持久化防抖: pending静默>1.2s → 重写CFG density行 + 装载 ──
static void flushDensityPending() {
    std::string path;
    float rho = 0;
    {
        std::lock_guard<std::mutex> lk(s_densMtx);
        if (s_densPending.empty()) return;
        double now = (double)clock() / CLOCKS_PER_SEC;  // 进程单调近似(clock()跨平台)
        for (auto it = s_densPending.begin(); it != s_densPending.end();) {
            if (now - it->second.second >= 1.2) {
                path = it->first;
                rho = it->second.first;
                it = s_densPending.erase(it);
                break;  // 单条/帧即可(面板滑条单线程)
            }
            ++it;
        }
    }
    if (path.empty()) return;
    // #2432直调导入类型: key="json:<ident>" → 更新JSON条目(setDensity已即时生效)
    if (path.compare(0, 5, "json:") == 0) {
        std::string idn = path.substr(5);
        std::lock_guard<std::mutex> lk(s_importsMtx);
        for (auto &r : s_imports)
            if (r.ident == idn) { r.density = rho; saveImportsJson(); break; }
        return;
    }
    std::error_code ec;
    FILE *fp = _wfopen(fs::u8path(path).wstring().c_str(), L"rb");
    if (!fp) return;
    std::string content;
    {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) content.append(buf, n);
        fclose(fp);
    }
    const std::string prefix = "  density = ";   // 只改CFG行(生成格式确定)
    size_t pos = content.find(prefix);
    if (pos == std::string::npos) return;        // 手写注册脚本(非本向导生成): 只活接
    size_t eol = content.find('\n', pos);
    if (eol == std::string::npos) eol = content.size();
    char line[64];
    snprintf(line, sizeof(line), "  density = %.3f,", rho);
    content.replace(pos, eol - pos, line);
    fp = _wfopen(fs::u8path(path).wstring().c_str(), L"wb");
    if (!fp) return;
    fwrite(content.data(), 1, content.size(), fp);
    fclose(fp);
    hotreload::loadLuaScript("import", path);   // 防抖到达: 热重载持久化
}

// ── 待处理预设: lua异步注册(typeByName就绪)后创建预设列表按钮 ──
static void tickPendingPreset() {
    if (!s_pending.active || s_pending.added) return;
    if (++s_pending.lifetime > 3600) {   // 注册60s窗口未就绪: 放弃(仅脚本装载)
        s_pending.active = false;
        return;
    }
    int ty = ParticleRegistry::instance().typeByName(s_pending.ident);
    if (ty < 0) return;                  // 仍在lua幂等重试窗口
    s_pending.active = false;
    if (!g_particleUI) return;
    ParticleSettings s{};                // 默认值+导入采集项(面板可调, 预设携带)
    s.selectedType = ty;                 // 会话内数字id(重启按名解析)
    s.selectedTypeName = s_pending.ident;
    s.paramSize = s_pending.size;
    s.paramLife = s_pending.life;
    s.vfxA = s_pending.density;          // 面板密度滑条通道(register_type panel vfxA)
    int pid = g_particleUI->addImportedPreset(s_pending.presetName.c_str(), s);
    if (pid >= 0) {
        s_pending.added = true;
        settingsSave();                  // 持久化(settings_ui L2038序列化链)
    }
}

// 按约定路径找导入脚本(类型名→sanitizeIdent→文件名; 与生成同构)
static fs::path importLuaPathForTypeName(const std::string &typeName) {
    fs::path dir = luaScriptDir();
    if (dir.empty()) return {};
    fs::path p = dir / ("particle-import-" + sanitizeIdent(typeName) + ".lua");
    std::error_code ec;
    return fs::exists(p, ec) ? p : fs::path();
}

}  // namespace

// 每帧tick入口(renderUI顶部调用, 面板早退前) — 密度防抖持久化 +
// 预设派生(旧lua/直调两体系) + 直调导入启动重放
void importFrameTick() {
    flushDensityPending();
    tickPendingPreset();
    tickImports();
}

void importDensityChanged(const std::string &typeName, float density) {
    // 即时活接: registry setDensity (物理uTypeDensityArr版本驱动缓存刷新)
    auto &reg = ParticleRegistry::instance();
    int ty = reg.typeByName(typeName);
    if (ty >= 0)
        reg.setDensity(ty, density);
    // 持久化分流: 直调导入类型(JSON条目s_imports匹配)优先; 旧lua源按约定
    // 路径找生成脚本 → pending防抖重写CFG+热重载 (#2432风主令16:04)
    std::string key;
    {
        std::lock_guard<std::mutex> lk(s_importsMtx);
        std::string idn = sanitizeIdent(typeName);
        for (const auto &r : s_imports)
            if (r.ident == idn) { key = "json:" + r.ident; break; }
    }
    if (key.empty()) {
        fs::path p = importLuaPathForTypeName(typeName);
        if (!p.empty()) key = p.u8string();
    }
    if (!key.empty()) {
        std::lock_guard<std::mutex> lk(s_densMtx);
        s_densPending[key] = {density, (double)clock() / CLOCKS_PER_SEC};
    }
}

// #2477: 删除导入记录 — 预设按钮删除时联动卸载import数据; 记录在则
// 启动重放tickImports每次运行都会重新派生预设按钮("删了又自动多出一个")
void importRemoveRecord(const std::string &ident) {
    if (ident.empty()) return;
    std::lock_guard<std::mutex> lk(s_importsMtx);
    for (auto it = s_imports.begin(); it != s_imports.end(); ++it) {
        if (it->ident != ident) continue;
        s_imports.erase(it);
        saveImportsJson();
        dbgPrint("[particle_import] 删除导入记录 %s (预设按钮已删, 联动卸载)\n",
                 ident.c_str());
        return;
    }
}

// ── 向导弹窗渲染(特效编辑面板每帧调用; tick归importFrameTick) ──
void drawImportWizard() {
    if (!s_wiz.open.load()) return;
    if (!ImGui::IsPopupOpen("###importwiz")) ImGui::OpenPopup("###importwiz");
    int ph = s_wiz.phase.load();
    // 面板加倍+可调大小(#11462): modal popup不强制AutoResize(L12678), flags=0→可拖可缩放
    const std::string wtitle = std::string(TR("导入3D模型粒子类型")) + "###importwiz";
    ImGui::SetNextWindowSize(ImVec2(1040, 860), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal(wtitle.c_str(), nullptr, 0)) {
        if (!ImGui::IsPopupOpen("###importwiz")) {  // ESC等外部关闭: 收尾
            s_wiz.open = false;
            s_wiz.phase = 0;
        }
        return;
    }
    std::lock_guard<std::mutex> lk(s_wiz.mtx);
    if (ph == 1) {
        ImGui::TextDisabled("%s", TR("解析场景中... (大文件约1-3秒)"));
        ImGui::TextDisabled("%s", s_wiz.pathUtf8.c_str());
    } else if (ph == 3) {
        ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "%s", TR("解析失败"));
        ImGui::TextWrapped("%s", s_wiz.err.c_str());
        if (ImGui::Button((std::string(TR("关闭")) + "###impclose").c_str())) {
            s_wiz.open = false;
            s_wiz.phase = 0;
            ImGui::CloseCurrentPopup();
        }
    } else if (ph == 2) {
        ImGui::TextUnformatted(TR("预设名"));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(240);
        ImGui::InputText("###impname", s_wiz.typeName, sizeof(s_wiz.typeName));
        ImGui::TextDisabled("%s", s_wiz.pathUtf8.c_str());
        ImGui::Separator();

        // 全选/反选 (风主令 15:24)
        if (ImGui::Button(TR("全选###impall")))
            for (auto &m : s_wiz.models) m.sel = true;
        ImGui::SameLine();
        if (ImGui::Button(TR("反选###impinv")))
            for (auto &m : s_wiz.models) m.sel = !m.sel;
        ImGui::SameLine();
        // #2432风主令16:04: 合并勾选 — 所选模型合并为一个mesh导入(图集+UV
        // 重映射); 勾选时骨骼动画禁用(多骨架蒙皮无法合并, 强制静态)
        int selNow = 0;
        for (auto &m : s_wiz.models) if (m.sel) selNow++;
        ImGui::BeginDisabled(selNow < 2);
        ImGui::Checkbox(TR("合并###impmerge"), &s_wiz.mergeMesh);
        ImGui::EndDisabled();
        if (s_wiz.mergeMesh && ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", TR("合并=所选模型拼为一个mesh导入(跨材质自动图集)\n骨骼动画合并后不可用, 将以静态导入"));
        float listH = ImGui::GetContentRegionAvail().y - 210.0f;   // 预留动画列表+按钮行
        if (listH < 240.0f) listH = 240.0f;
        ImGui::BeginChild("###impmodels", ImVec2(0, listH), ImGuiChildFlags_Borders);
        int selCount = 0;
        for (auto &m : s_wiz.models) {
            ImGui::PushID(m.idx);
            char lbl[512];
            auto q8 = [](float v) { int c = (int)(v * 255.f + 0.5f);
                                    return c < 0 ? 0 : (c > 255 ? 255 : c); };
            if (m.solid) {   // 纯色材质组 → 显示材质色(无贴图尺寸)
                snprintf(lbl, sizeof(lbl), "%s  #%02X%02X%02X  %d %s%s", m.name.c_str(),
                         q8(m.color[0]), q8(m.color[1]), q8(m.color[2]), m.tris,
                         TR("面"), m.skinned ? TR("[骨骼]") : "");
            } else {
                snprintf(lbl, sizeof(lbl), "%s  [%dx%d]  %d %s%s", m.name.c_str(),
                         m.w, m.h, m.tris, TR("面"),
                         m.skinned ? TR("[骨骼]") : "");
            }
            ImGui::Checkbox(lbl, &m.sel);
            if (!m.sel) ImGui::BeginDisabled();
            ImGui::SameLine();
            ImGui::TextDisabled("model=%d %s", m.idx, m.tex.c_str());
            if (!m.sel) ImGui::EndDisabled();
            ImGui::PopID();
            if (m.sel) selCount++;
        }
        ImGui::EndChild();

        ImGui::Separator();
        // ── 骨骼动画多选列表 (#11494+风主令15:24): 全选/反选按钮; 最低置位clip=自动播放 ──
        // #2432: 合并模式下禁用(多骨架蒙皮无法合并→强制静态)
        if (s_wiz.mergeMesh) ImGui::BeginDisabled();
        if (!s_wiz.clips.empty()) {
            size_t nClip = std::min<size_t>(s_wiz.clips.size(), 64);
            const uint64_t allMask = (nClip >= 64) ? ~0ull : ((1ull << nClip) - 1);
            ImGui::TextUnformatted(TR("骨骼动画 (可多选)"));
            ImGui::SameLine();
            if (ImGui::Button(TR("全选###imanall"))) s_wiz.animSelMask = allMask;
            ImGui::SameLine();
            if (ImGui::Button(TR("反选###imaninv"))) s_wiz.animSelMask ^= allMask;
            ImGui::SameLine();
            if (ImGui::Button(TR("无动画###imannone"))) s_wiz.animSelMask = 0;
            ImGui::PushID("imanlist");
            int rows = (int)std::min<size_t>(nClip, 6);
            if (ImGui::BeginListBox("##lb", ImVec2(0, rows * ImGui::GetTextLineHeightWithSpacing() + 8))) {
                for (size_t i = 0; i < nClip; i++) {
                    char lbl[128];
                    snprintf(lbl, sizeof(lbl), "%s #%d (%.1fs)",
                             s_wiz.clips[i].name.empty() ? TR("clip")
                                                         : s_wiz.clips[i].name.c_str(),
                             (int)i, s_wiz.clips[i].duration);
                    bool on = (s_wiz.animSelMask >> i) & 1;
                    if (ImGui::Selectable(lbl, on))
                        s_wiz.animSelMask ^= (1ull << i);
                }
                ImGui::EndListBox();
            }
            ImGui::PopID();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", TR("多选骨骼动画clip; 首个选中clip=导入自动播放; 全不选=静态bind pose"));
        } else {
            ImGui::TextDisabled("%s", TR("骨骼动画: 无 (场景无动画clip)"));
        }
        if (s_wiz.mergeMesh) ImGui::EndDisabled();

        ImGui::Separator();
        bool canImport = selCount > 0 && s_wiz.typeName[0] != '\0';
        if (!canImport) ImGui::BeginDisabled();
        if (ImGui::Button((std::string(TR("导入")) + "###impgo").c_str(),
                          ImVec2(120, 0))) {
            // #2432风主令16:04: C++直调注册管线(不生成lua) — JSON持久化+
            // 后台线程幂等重试(粒子/owner就绪窗口); 预设按钮tick派生
            ImportRecord rec;
            rec.ident = sanitizeIdent(s_wiz.typeName);
            rec.presetName = std::string(s_wiz.typeName);
            rec.path = s_wiz.pathUtf8;
            rec.density = kDefDensity;
            rec.merge = s_wiz.mergeMesh && selCount > 1;
            for (auto &m : s_wiz.models)
                if (m.sel) rec.items.push_back({m.idx, m.name});
            rec.animMask = rec.merge ? 0 : s_wiz.animSelMask;  // 合并=静态
            {
                std::lock_guard<std::mutex> lk(s_importsMtx);
                bool rep = false;
                for (auto &r : s_imports)
                    if (r.ident == rec.ident) { r.items = rec.items;
                        r.path = rec.path; r.presetName = rec.presetName;
                        r.merge = rec.merge; r.animMask = rec.animMask;
                        rep = true; break; }
                if (!rep) s_imports.push_back(rec);
                saveImportsJson();
            }
            std::thread(importRetryLoop, rec).detach();
            // 风主令15:27: 导入完成直接关向导+toast提示(不留提示窗)
            g_viewer.showToast(std::string(TR("导入完成 — 预设按钮已加入列表")) +
                                   ": " + rec.presetName,
                               3.5, kToastColReloadOk);
            s_wiz.open = false;
            s_wiz.phase = 0;
            ImGui::CloseCurrentPopup();
        }
        if (!canImport) ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button(TR("取消###impcancel"))) {
            s_wiz.open = false;
            s_wiz.phase = 0;
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::EndPopup();
}

}  // namespace particles

namespace particles {
void openImportFileDialog() {
    if (s_wiz.dialogRunning.exchange(true)) return;   // 对话框已开
    std::thread(dialogThread).detach();
}
}  // namespace particles
