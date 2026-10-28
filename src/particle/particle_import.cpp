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
    char typeName[96] = {};               // 预设名(=lua注册名sanitizeIdent后)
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

// ── lua注册脚本生成 (fitLength=鱼群基准自动, max_tris=0, skeletal按选择) ──
static std::string buildLuaScript() {
    std::string ident = sanitizeIdent(s_wiz.typeName);
    std::string dir = fs::u8path(s_wiz.pathUtf8).parent_path().u8string();
    bool skeletal = s_wiz.animSelMask != 0;   // 0=无动画(静态bind pose); 非零=骨骼(最低位clip自动播)
    std::string items;
    int nSel = 0;
    for (const auto &mo : s_wiz.models) {
        if (!mo.sel) continue;
        char buf[512];
        std::string nm = luaSafe(mo.name);
        const char *nl = (nSel % 2 == 1) ? "\n" : "";
        snprintf(buf, sizeof(buf), "    { model = %d, name = [[%s]] },%s",
                 mo.idx, nm.c_str(), nl);
        items += buf;
        nSel++;
    }
    char head[8192];   // 模板+items(≤16项)全长~3KB — 旧2048实测截断致lua语法错(#2432风主#11500)
    int hlen = snprintf(head, sizeof(head),
        "-- ============================================================================\n"
        "-- particle-import-%s.lua — 导入3D模型粒子类型 (特效面板\"导入\"自动生成)\n"
        "-- 模型: %s\n"
        "-- 本脚本是该类型的唯一注册源: 启动自动加载; 编辑保存后自动热重载\n"
        "-- (改 density/fitLength 等参数即刻生效并重建模型)。预设列表按钮按名\n"
        "-- (NAME)绑定本类型 — hidden=true 不进类型按钮区。\n"
        "-- ============================================================================\n"
        "local NAME = [[%s]]\n"
        "local PATH = [[%s]]\n"
        "local TEXDIR = [[%s]]\n"
        "local CFG = {\n"
        "  density = %.3f,      -- 水中密度g/cm³(0=禁用; <1上浮 =1悬浮 >1下沉)\n"
        "  size = %.1f,         -- 默认粒子大小\n"
        "  life = %.1f,         -- 寿命秒(30顶格=无限常驻)\n"
        "  fitLength = %.3f,    -- 鱼群内嵌统一缩放基准(#11494, 导入自动)\n"
        "  maxTris = %d,        -- 面数上限(0=全量不限制)\n"
        "  skeletal = %s,       -- 骨骼动画(true=默认clip自动播; false=静态)\n"
        "  yawQuarters = 0,     -- 朝向(0-3 ×90°)\n"
        "  items = {\n%s\n  },\n"
        "}\n"
        "local TAG = [[import:%s]]\n"
        "\n"
        "local function applyOnce()\n"
        "  local r = fcc.rpc(\"particle\", \"register_type\", {\n"
        "    name = NAME, behavior = 18,   -- 18=静态mesh域(通用3D模型渲染)\n"
        "    variants = #CFG.items, density = CFG.density, size = CFG.size,\n"
        "    hidden = true,     -- 预设列表入口(#11494); 不进类型按钮区\n"
        "    panel = { { param = \"vfxA\", label = [[%s]], min = 0.05, max = 20.0,\n"
        "      fmt = \"%%.2f g/cm³\", default = CFG.density,\n"
        "      tip = [[水中密度(浮力交互): <1上浮 =1悬浮 >1下沉; 拖动即时生效]] } },\n"
        "    defaults = {\n"
        "      life = CFG.life,   -- 寿命(30顶格=无限常驻; 否则n秒消亡)\n"
        "      speed = 0,         -- 初速0(重力/受风保持自然默认: 掉落+漂移)\n"
        "    },\n"
        "    count = 30, light_roll = 90, light_pitch = 15, _caller = TAG })\n"
        "  if type(r) ~= \"table\" or not r.ok then\n"
        "    print(\"[\" .. TAG .. \"] register_type: \" .. tostring(r and r.error))\n"
        "    return false end\n"
        "  local ty = r.type\n"
        "  for i, it in ipairs(CFG.items) do\n"
        "    fcc.rpc(\"particle\", \"register_variant\", {\n"
        "      type = ty,   -- slot缺省=段内自动顺序分配(动态类型绝对槽位免猜)\n"
        "      id = \"%s_\" .. i, cn = it.name, en = it.name })\n"
        "  end\n"
        "  local items = {}\n"
        "  for i, it in ipairs(CFG.items) do\n"
        "    items[#items + 1] = { model = it.model, variant = i - 1 } end\n"
        "  local m = fcc.rpc(\"particle\", \"model_to_particle\", {\n"
        "    path = PATH, type = ty, items = items,\n"
        "    fitLength = CFG.fitLength, max_tris = CFG.maxTris,\n"
        "    skeletal = CFG.skeletal,\n"
        "    yawQuarters = CFG.yawQuarters, tex_dirs = { TEXDIR } })\n"
        "  if type(m) ~= \"table\" or not m.ok then\n"
        "    print(\"[\" .. TAG .. \"] model_to_particle: \" .. tostring(m and m.error))\n"
        "    return false end\n"
        "  _G[TAG .. \".TYPE\"] = ty\n"
        "  print(\"[\" .. TAG .. \"] 注册完成 type=\" .. ty .. \" 变体\" .. #items)\n"
        "  return true\n"
        "end\n"
        "\n"
        "-- 幂等重试(register_type同名幂等; 粒子/GL未就绪自动重试)\n"
        "local KEY = \"__IMP_%s\"\n"
        "local gen = (_G[KEY] or 0) + 1\n"
        "_G[KEY] = gen\n"
        "local applied = false\n"
        "local function tryApply()\n"
        "  local ok, r = pcall(applyOnce)\n"
        "  applied = ok and r == true\n"
        "end\n"
        "tryApply()\n"
        "if not applied then\n"
        "  local n = 0\n"
        "  fcc.on_update(function()\n"
        "    if _G[KEY] ~= gen or applied then return end\n"
        "    n = n + 1\n"
        "    if n > 600 then return end\n"
        "    tryApply()\n"
        "    if applied then print(\"[\" .. TAG .. \"] 延迟就绪: 注册完成\")\n"
        "    elseif n == 600 then print(\"[\" .. TAG .. \"] 重试达上限放弃\") end\n"
        "  end)\n"
        "end\n",
        ident.c_str(), luaSafe(s_wiz.pathUtf8).c_str(), luaSafe(s_wiz.typeName).c_str(),
        luaSafe(s_wiz.pathUtf8).c_str(), luaSafe(dir).c_str(),
        kDefDensity, kDefSize, kDefLife,
        kFishBaselineFitLength, 0, skeletal ? "true" : "false",
        items.c_str(), ident.c_str(), kDensityLabel,
        ident.c_str(), ident.c_str());
    if (hlen < 0 || hlen >= (int)sizeof(head)) return "";   // 截断防御(超长键名/路径)
    std::string body = head;
    body +=
        "\n"
        "-- ============================================================================\n"
        "-- ★ 行为/交互脚本区 — 自由编辑, 保存后自动热重载生效\n"
        "-- 类型id: local ty = _G[[import:" + ident + ".TYPE]] (注册完成后有效)\n"
        "-- 能力速查:\n"
        "--   fcc.rpc('particle','emitters.add',{type=ty,rate=10,max=100})  新建发射器\n"
        "--   fcc.rpc('particle','emitters.update',{id=N,emitRate=20,...})  调整发射器\n"
        "--   fcc.rpc('particle','spawn_batch',{items={x,y,z,size,vx,vy,vz,\n"
        "--       life,type,variant,emitter,tag,pin,hue,light,0,fx1..fx4}})   定点出生\n"
        "--   fcc.rpc('particle','dump_particles',{type=ty})                 读取粒子流\n"
        "--   fcc.rpc('particle','kill_type',{type=ty})                      清场\n"
        "--   fcc.rpc('particle','set_params',{type=ty,variant=v,...})       变体参数\n"
        "--   fcc.rpc('particle','model_to_particle',{...})                  重建模型\n"
        "--   fcc.on_update(function(t) ... end)                             每帧回调\n"
        "-- 示例1: 周期性在画面中下部喷发3颗(取消注释启用)\n"
        "-- local acc = 0\n"
        "-- fcc.on_update(function(t)\n"
        "--   local ty = _G[[import:" + ident + ".TYPE]]\n"
        "--   if not ty then return end\n"
        "--   acc = acc + t\n"
        "--   if acc > 3 then acc = 0\n"
        "--     fcc.rpc('particle','spawn_batch',{items={\n"
        "--       0,-200,0, 60, 0,20,0, 15, ty, 0, -1,0, 0,-1,0.5,0, 0,0,0,0 }})\n"
        "--   end\n"
        "-- end)\n"
        "-- ============================================================================\n";
    return body;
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

void importDensityChanged(const std::string &typeName, float density) {
    // 即时活接: registry setDensity (物理uTypeDensityArr版本驱动缓存刷新)
    auto &reg = ParticleRegistry::instance();
    int ty = reg.typeByName(typeName);
    if (ty >= 0)
        reg.setDensity(ty, density);
    // 持久化: 按约定路径找生成脚本 → pending防抖重写CFG+热重载
    fs::path p = importLuaPathForTypeName(typeName);
    if (!p.empty()) {
        std::lock_guard<std::mutex> lk(s_densMtx);
        s_densPending[p.u8string()] = {density, (double)clock() / CLOCKS_PER_SEC};
    }
}

// ── 向导弹窗渲染(特效编辑面板每帧调用) ──
void drawImportWizard() {
    tickPendingPreset();   // 每帧驱动(注册就绪→预设列表按钮)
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

        ImGui::TextUnformatted(TR("模型 (选择一个或多个, 加入该类型的变体)"));
        ImGui::SameLine();
        // 全选/反选 (风主令 15:24)
        if (ImGui::Button(TR("全选###impall")))
            for (auto &m : s_wiz.models) m.sel = true;
        ImGui::SameLine();
        if (ImGui::Button(TR("反选###impinv")))
            for (auto &m : s_wiz.models) m.sel = !m.sel;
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

        ImGui::Separator();
        bool canImport = selCount > 0 && s_wiz.typeName[0] != '\0';
        if (!canImport) ImGui::BeginDisabled();
        if (ImGui::Button((std::string(TR("导入")) + "###impgo").c_str(),
                          ImVec2(120, 0))) {
            fs::path dir = luaScriptDir();
            std::string ident = sanitizeIdent(s_wiz.typeName);
            if (dir.empty()) {
                s_wiz.err = "lua script dir not found";
                s_wiz.phase = 3;
            } else {
                fs::path scriptPath = dir / ("particle-import-" + ident + ".lua");
                std::string code = buildLuaScript();
                FILE *fp = _wfopen(scriptPath.wstring().c_str(), L"wb");
                if (fp) {
                    fwrite(code.data(), 1, code.size(), fp);
                    fclose(fp);
                    // 即时装载(注册管线在lua worker执行, 幂等重试); 预设轮询创建
                    hotreload::loadLuaScript("import", scriptPath.u8string());
                    s_pending = PendingPreset{};
                    s_pending.active = true;
                    s_pending.ident = ident;
                    s_pending.presetName = std::string(s_wiz.typeName);
                    // 风主令15:27: 导入完成直接关向导+toast提示(不留提示窗)
                    g_viewer.showToast(std::string(TR("导入完成 — 预设按钮已加入列表")) +
                                           ": " + s_pending.presetName,
                                       3.5, kToastColReloadOk);
                    s_wiz.open = false;
                    s_wiz.phase = 0;
                    ImGui::CloseCurrentPopup();
                } else {
                    s_wiz.err = "write failed: " + scriptPath.u8string();
                    s_wiz.phase = 3;
                }
            }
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
