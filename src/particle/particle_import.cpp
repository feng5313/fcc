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
#include "crt_safe.h"
#include "particle_import.h"
#include "../worker_pool.h"   // #3115 命名线程生命周期（导入/重试/对话框线程入注册表）

#include <windows.h>
#include <commdlg.h>
#include "../platform_win32.h"  // g_hwnd: 对话框owner(顶置模式不被主窗盖住)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../hot_reload.h"
#include "../config.h"             // g_config.particleImports (#2477)
#include "../log.h"               // dbgPrint (直调注册失败诊断)
#include "../fbx_scene_cache.h"   // fbxSceneCacheLoad(与fbx.mesh_groups共用缓存)
#include "../i18n.h"              // _(key) 六语言词条 (#11502)
#include "../viewer.h"            // g_viewer.showToast (导入完成toast, 风主令15:27)
#include "../self_installer.h"    // (#2480) 分享程序运行态: 尾部imports并集+模型提取根
#include "imgui.h"
#include "../ui_tooltip.h"  // uiTip: 悬浮提示自动换行(#2829)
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

// 模型缩放基准 (#13536/#13546风主令: 默认渲染大小=木箱)。器物域实际链:
// 渲染px = mesh顶点域 × size × sizeScale(5); 器物mesh=基准域(锚=啤酒瓶
// 1.0)×kRealScale烘焙(#12366: 发射链不再乘算user.w), 木箱kRealScale=
// 0.50/0.24=2.0833 → 木箱默认(size10)渲染≈2.0833×10×5=104px@1080。
// 导入模型同语义对齐: fitLength=木箱等效mesh域(全长归一2.0833)。
// 旧值0.5按"木箱真实米域"误算(器物mesh非米域), 实测偏小4.17倍(#13546)。
constexpr float kFishBaselineFitLength = 2.0833f;
constexpr float kImportSizeScale = 5.0f;

// 面板密度滑条i18n标签约定 (particle_ui regPanel循环按此label匹配活接)
constexpr const char *kDensityLabel = "密度(g/cm³)";

// 导入类型默认参数 (特效编辑面板可调 — 预设携带; 向导无滑条)
constexpr float kDefDensity = 1.0f;   // 水中密度g/cm³(<1上浮 =1悬浮 >1下沉)
constexpr float kDefSize = 10.0f;     // 默认大小(与器物默认滑条10一致)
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

// lua脚本目录(exe目录向上找lua/explorer.lua; 与热重载扫描根一致)
static fs::path luaScriptDir() {
    fs::path exe = fs::u8path(impExeDirUtf8());
    for (int up = 0; up < 5 && !exe.empty(); up++) {
        std::error_code ec;
        if (fs::exists(exe / "lua" / "explorer.lua", ec))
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
    OwnedDialogTopmostGuard topmostGuard;  // 对话框后主窗 band 被迁移则恢复
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;  // owner=主窗: 顶置模式下对话框共享topmost band不被主窗盖住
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
    fcc::threads::spawn("particle/import-parse", [path] { parseThread(path); });   // #3115 命名注册
    s_wiz.dialogRunning = false;
}

// ── #2432风主令16:04: 导入=C++直调注册管线(不生成lua); lua指定归面板 ──
// 持久化: g_config.particleImports (fcc.json particle.imports; 启动重放)
struct ImportItem {
    int model = -1;         // 模型组序号(fbx分组算法派生, 漂移敏感)
    std::string name;       // 变体显示名(FBX节点名)
    std::string tex;        // A4(#2859): 模型组键(贴图名/@solidN键) — 序号漂移时
                            // 的稳定回退键(引擎侧 tex 优先, 与 mesh 集合语义等价)
};
struct ImportRecord {
    std::string ident;         // 注册名(sanitizeIdent)
    std::string presetName;    // 预设显示名
    std::string path;          // 模型文件路径
    float density = kDefDensity;
    bool merge = false;                      // 合并为单mesh(跨组图集)
    std::vector<ImportItem> items;           // 导入模型组清单
    uint64_t animMask = 0;                   // 骨骼动画多选(合并时强制0)
    // 运行时字段(不持久化): 启动重放单次启动/预设按钮已建
    bool started = false;
    bool presetAdded = false;
    bool wizard = false;      // 本次会话经向导导入(成功/失败toast由tick发)
};
std::vector<ImportRecord> s_imports;
std::mutex s_importsMtx;                     // JSON读写+向导线程
// #2766: 注册全链(register_type+variants+model_to_particle)成功的ident集合 —
// 预设按钮仅对成功者派生: 半链失败(类型已建但mesh/贴图未传)的按钮点击=
// 空mesh粒子不可见。importRetryLoop(后台)写, tickImports(UI线程)读。
std::set<std::string> s_regOk;
std::map<std::string, std::string> s_regFail;   // ident → 终态错误(toast一次)

// ── #2480 安装版导入资产落位: <exe>/res/import/<ident>/ 自包含副本 ──
// 安装版(已安装布局)导入的模型+外部依赖复制到该子目录, 重新打包安装/
// 分享程序时随 fcc.json 一起带走; 非安装版(开发树/安装程序运行态)用原
// 路径不复制。子目录按 ident 隔离: 同 ident 重导入=清空重建, 删除记录=
// 整目录移除, 无引用计数与残留问题。

// 已安装布局判定(与 self_installer.cpp makeInstaller 收集口径一致):
// exe 目录含 uninstall.exe / uninstall_manifest.txt
static bool impInstalledLayout() {
    std::error_code ec;
    fs::path exe = fs::u8path(impExeDirUtf8());
    return fs::exists(exe / "uninstall.exe", ec) ||
           fs::exists(exe / "uninstall_manifest.txt", ec);
}

// 路径统一小写'/'分隔(前缀/相等比较用, Windows 路径不区分大小写)
static std::string impNormPath(const fs::path &p) {
    std::string s = p.generic_u8string();
    for (auto &c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// 同内容文件判定(等大小时逐字节比对; 复制幂等用)
static bool impFileSame(const fs::path &a, const fs::path &b, uintmax_t sz) {
    FILE *fa = fcc::wfopen(a.wstring().c_str(), L"rb");
    FILE *fb = fcc::wfopen(b.wstring().c_str(), L"rb");
    if (!fa || !fb) {
        if (fa) fclose(fa);
        if (fb) fclose(fb);
        return false;
    }
    char bufA[65536], bufB[65536];
    uintmax_t left = sz;
    bool same = true;
    while (left > 0) {
        size_t want = left < sizeof(bufA) ? (size_t)left : sizeof(bufA);
        size_t na = fread(bufA, 1, want, fa), nb = fread(bufB, 1, want, fb);
        if (na != want || nb != want || memcmp(bufA, bufB, na) != 0) {
            same = false;
            break;
        }
        left -= na;
    }
    fclose(fa);
    fclose(fb);
    return same;
}

// 复制单文件(同一文件/目标已同内容=幂等跳过); 失败 err="文件名 (err=N)"
static bool impCopyFile(const fs::path &src, const fs::path &dst,
                        std::string &err) {
    std::error_code ec;
    if (fs::exists(dst, ec)) {
        if (fs::equivalent(src, dst, ec) && !ec) return true;   // 同一文件
        uintmax_t ss = fs::file_size(src, ec);
        std::error_code ec2;
        uintmax_t ds = fs::file_size(dst, ec2);
        if (!ec && !ec2 && ss == ds && impFileSame(src, dst, ss)) return true;
    }
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        char buf[300];
        snprintf(buf, sizeof buf, "%s (err=%d)",
                 src.filename().generic_string().c_str(), ec.value());
        err = buf;
        return false;
    }
    return true;
}

// .gltf 外部依赖收集: buffers[].uri + images[].uri 中非 data:/网络/绝对
// 路径的 uri(fastgltf 按模型目录相对解析; .glb 自包含无需收集)
static void impGltfDepends(const std::string &gltfPath,
                           std::set<std::string> &rels) {
    FILE *fp = fcc::wfopen(fs::u8path(gltfPath).wstring().c_str(), L"rb");
    if (!fp) return;
    std::string content;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) content.append(buf, n);
    fclose(fp);
    try {
        auto j = nlohmann::json::parse(content);
        for (const char *sec : {"buffers", "images"}) {
            if (!j.contains(sec) || !j[sec].is_array()) continue;
            for (const auto &e : j[sec]) {
                if (!e.contains("uri") || !e["uri"].is_string()) continue;
                std::string u = e["uri"].get<std::string>();
                if (u.empty() || u.rfind("data:", 0) == 0) continue;
                if (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0)
                    continue;
                if ((u.size() > 1 && u[1] == ':') || u[0] == '/' ||
                    u[0] == '\\')
                    continue;   // 盘符/根/UNC 绝对路径
                rels.insert(u);
            }
        }
    } catch (const nlohmann::json::exception& e) {
        LOGW("[导入] gltf依赖收集JSON损坏(无外部依赖可收集): %s\n", e.what());
    } catch (const std::exception& e) {
        LOGW("[导入] gltf依赖收集异常: %s\n", e.what());
    } catch (...) {
        LOGW("[导入] gltf依赖收集未知异常\n");
    }
}

// 安装版导入资产复制(#2480): 模型+外部依赖 → res/import/<ident>/。
// 成功后 rec.path 改指副本(持久化相对化由 saveImportsJson 负责); 非安装
// 版原样返回 true。models=向导组清单(.fbx 外部贴图按选中组短名收集)。
static bool impCopyAssets(ImportRecord &rec,
                          const std::vector<ImportModel> &models,
                          std::string &err) {
    err.clear();
    if (!impInstalledLayout()) return true;   // 非安装版: 原路径不复制
    fs::path src = fs::u8path(rec.path);
    std::error_code ec;
    if (!fs::exists(src, ec) || !fs::is_regular_file(src, ec)) {
        err = src.filename().generic_string() + " (source missing)";
        return false;
    }
    fs::path root = fs::u8path(impExeDirUtf8()) / "res" / "import" /
                    fs::u8path(rec.ident);
    // 源已在目标目录内(重复导入既有副本): 不清目录(保住源), 幂等重放;
    // 否则同 ident 重导入=旧依赖清空重建
    if (impNormPath(src).rfind(impNormPath(root) + "/", 0) != 0)
        fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    if (ec) {
        err = "res/import/" + rec.ident + " (err=" +
              std::to_string(ec.value()) + ")";
        return false;
    }
    fs::path dstModel = root / src.filename();
    if (!impCopyFile(src, dstModel, err)) return false;
    std::string ext = src.extension().generic_string();
    for (auto &c : ext) c = (char)tolower((unsigned char)c);
    // 相对 uri 段安全检查(拒绝 ./、../ 穿越与空段)
    auto safeRel = [](const std::string &u) {
        if (u.empty()) return false;
        size_t s = 0;
        for (;;) {
            size_t e = u.find('/', s);
            std::string seg = u.substr(
                s, e == std::string::npos ? std::string::npos : e - s);
            if (seg.empty() || seg == "." || seg == "..") return false;
            if (e == std::string::npos) return true;
            s = e + 1;
        }
    };
    if (ext == ".gltf") {
        // 外部 .bin/贴图: uri 相对结构保留(fastgltf 按模型目录拼接解析)
        std::set<std::string> rels;
        impGltfDepends(rec.path, rels);
        fs::path srcDir = src.parent_path();
        for (const auto &u : rels) {
            if (!safeRel(u)) continue;
            fs::path relDst = root / fs::u8path(u);
            fs::create_directories(relDst.parent_path(), ec);
            if (!impCopyFile(srcDir / fs::u8path(u), relDst, err)) return false;
        }
    } else if (ext == ".fbx") {
        // 外部贴图: 选中组短名(排除 @mat: 纯色合成键), 源目录同名复制;
        // 兜底源目录兄弟 textures/ 按 stem 枚举命中(fbx_model
        // tryStemInDir 同口径 — fbx 内扩展名不可靠)
        std::set<std::string> tex;
        for (const auto &m : models)
            if (m.sel && !m.solid && !m.tex.empty() && m.tex[0] != '@')
                tex.insert(m.tex);
        fs::path srcDir = src.parent_path();
        for (const auto &t : tex) {
            std::error_code ec2;
            fs::path cand = srcDir / fs::u8path(t);
            if (fs::exists(cand, ec2)) {
                if (!impCopyFile(cand, root / cand.filename(), err)) return false;
                continue;
            }
            std::string stem = fs::u8path(t).stem().u8string();
            fs::path txDir = srcDir.parent_path() / "textures";
            if (stem.empty() || !fs::is_directory(txDir, ec2)) continue;
            for (fs::directory_iterator it(txDir, ec2), end;
                 it != end && !ec2; it.increment(ec2)) {
                if (!it->is_regular_file(ec2)) continue;
                if (it->path().stem().u8string() != stem) continue;
                if (!impCopyFile(it->path(), root / it->path().filename(),
                                 err))
                    return false;
                break;
            }
        }
    }
    rec.path = dstModel.u8string();
    return true;
}

// (#2480) 相对路径解析根: 安装程序版(分享程序运行态)=尾部资源提取目录
// (%TEMP%\fcc_self — 尾部 res/import/** 已由 selfinst::importAssetsRoot
// 幂等提取); 其余(已安装版/开发树)=exe 目录。saveImportsJson 相对化同源。
static std::string impAssetsRoot() {
    if (selfinst::isInstallerMode()) {
        std::string r = selfinst::importAssetsRoot();
        if (!r.empty()) return r;
    }
    return impExeDirUtf8();
}

// 导入记录读写: 持久化于 g_config.particleImports (fcc.json particle.imports)
static bool loadImportsJson() {
    std::error_code ec;   // 清除旧版独立文件残留
    fs::path legacy = fs::u8path(impExeDirUtf8()) / "particle-imports.json";
    if (fs::exists(legacy, ec)) fs::remove(legacy, ec);
    if (!g_config.particleImports.empty()) {
        try {
            for (auto &e : nlohmann::json::parse(g_config.particleImports)) {
                ImportRecord r;
                r.ident = e.value("ident", "");
                r.presetName = e.value("preset", "");
                r.path = e.value("path", "");
                // #2480: 相对路径(res/import 副本, 打包重放跨机器移植) →
                // 解析根拼接; 绝对路径原样(历史记录/非安装版原路径)
                if (!r.path.empty() &&
                    !(r.path.size() > 1 && r.path[1] == ':') &&
                    r.path[0] != '/' && r.path[0] != '\\')
                    r.path = impAssetsRoot() + "/" + r.path;
                r.density = e.value("density", kDefDensity);
                r.merge = e.value("merge", false);
                r.animMask = e.value("animMask", 0ull);
                for (auto &it : e.value("items", nlohmann::json::array()))
                    r.items.push_back({it.value("model", -1),
                                       it.value("name", ""),
                                       it.value("tex", "")});
                if (!r.ident.empty() && !r.path.empty() && !r.items.empty())
                    s_imports.push_back(std::move(r));
            }
        } catch (const nlohmann::json::exception& e) {
            LOGW("[导入] fcc.json导入记录JSON损坏(空导入列表): %s\n", e.what());
        } catch (const std::exception& e) {
            LOGW("[导入] 导入记录加载异常: %s\n", e.what());
        } catch (...) {
            LOGW("[导入] 导入记录加载未知异常(空导入列表)\n");
        }
    }
    // (#2480) 分享程序运行态: 尾部内嵌 fcc.json(分发者闭包)的导入记录
    // 并入(ident 去重, 本地优先) — 分享特效的类型注册数据源; 模型副本由
    // impAssetsRoot 提取自尾部 res/import/**。删除分发特效仅会话内有效
    // (重启还原; 安装后由真实 fcc.json 受控合并统一管理)。
    // ⚠调用方持 s_importsMtx(内部不再加锁)。
    if (selfinst::isInstallerMode()) {
        std::vector<uint8_t> raw;
        if (selfinst::readFile("fcc.json", raw)) {
            try {
                auto j = nlohmann::json::parse(raw);
                if (j.contains("particle") && j["particle"].is_object() &&
                    j["particle"].contains("imports") &&
                    j["particle"]["imports"].is_string()) {
                    auto arr = nlohmann::json::parse(
                        j["particle"]["imports"].get<std::string>());
                    if (arr.is_array()) {
                        for (const auto &e : arr) {
                            ImportRecord r;
                            r.ident = e.value("ident", "");
                            r.presetName = e.value("preset", "");
                            r.path = e.value("path", "");
                            if (!r.path.empty() &&
                                !(r.path.size() > 1 && r.path[1] == ':') &&
                                r.path[0] != '/' && r.path[0] != '\\')
                                r.path = impAssetsRoot() + "/" + r.path;
                            r.density = e.value("density", kDefDensity);
                            r.merge = e.value("merge", false);
                            r.animMask = e.value("animMask", 0ull);
                            for (auto &it : e.value("items",
                                                    nlohmann::json::array()))
                                r.items.push_back({it.value("model", -1),
                                                   it.value("name", ""),
                                                   it.value("tex", "")});
                            if (r.ident.empty() || r.path.empty() ||
                                r.items.empty())
                                continue;
                            bool dup = false;
                            for (const auto &x : s_imports)
                                if (x.ident == r.ident) { dup = true; break; }
                            if (!dup) s_imports.push_back(std::move(r));
                        }
                    }
                }
            } catch (const nlohmann::json::exception& e) {
                LOGW("[导入] 尾部fcc.json损坏(本地记录不受影响): %s\n", e.what());
            } catch (const std::exception& e) {
                LOGW("[导入] 尾部fcc.json处理异常: %s\n", e.what());
            } catch (...) {
                LOGW("[导入] 尾部fcc.json未知异常(本地记录不受影响)\n");
            }
        }
    }
    return !s_imports.empty();
}

static void saveImportsJson() {
    nlohmann::json arr = nlohmann::json::array();
    // #2480: 解析根内路径相对化持久化(res/import 副本随包移植到新机后
    // 路径仍有效); 其余(非安装版原路径)绝对路径原样。
    // 前缀=exe目录 或 安装程序版资产提取根(与 impAssetsRoot 同源)
    std::string prefixes[2] = {impExeDirUtf8() + "/", ""};
    if (selfinst::isInstallerMode()) {
        std::string r = selfinst::importAssetsRoot();
        if (!r.empty()) prefixes[1] = r + "/";
    }
    auto relify = [&](const std::string &p) {
        for (const auto &pf : prefixes)
            if (!pf.empty() && p.rfind(pf, 0) == 0)
                return p.substr(pf.size());
        return p;
    };
    for (const auto &r : s_imports) {
        nlohmann::json e = {
            {"ident", r.ident},   {"preset", r.presetName},
            {"path", relify(r.path)}, {"density", r.density},
            {"merge", r.merge},   {"animMask", r.animMask},
            {"items", nlohmann::json::array()}};
        for (const auto &it : r.items)
            e["items"].push_back({{"model", it.model}, {"name", it.name},
                                  {"tex", it.tex}});
        arr.push_back(std::move(e));
    }
    g_config.particleImports = arr.dump();
    settingsSave();   // 置脏节流落盘
}

// C++直调注册三连(与旧lua applyOnce同序列; rpcParticle并发安全+owner
// 路由内置)。not ready类错误=可重试, 硬错误=放弃。线程: 后台工作线程。
// ⚠失败判定=error 字段存在(RPC契约: register_variant 成功不写 ok、失败
// 只写 error; model_to_particle 失败 ok=false 但 relayout 挂起路径无
// error — out.ok 不可靠, 以 error 为准, model_to_particle 额外看 ok)。
// ⚠三次调用间 out 每次清空 — 防止上次调用的 error/ok 残留污染判定。
static bool runImportRegistration(const ImportRecord &rec, std::string &err) {
    err.clear();
    nlohmann::json out;
    // 失败取因: error 缺失时用默认串
    auto fail = [&out, &err](const char *def) {
        err = out.value("error", std::string());
        if (err.empty()) err = def;
        return false;
    };
    // #2766: 变体注册数必须与register_type声明的variants一致 — merge下
    // register_type只建1变体, 逐items注册第2个即"变体域满"硬失败 →
    // m2p永不执行 → 预设按钮(类型已建)空mesh不可见(粒子不显示根因)。
    const int nVar = rec.merge ? 1 : (int)rec.items.size();
    nlohmann::json rt = {
        {"name", rec.ident},
        {"behavior", 18},   // 18=静态mesh域(通用3D模型渲染)
        {"variants", nVar},
        {"density", rec.density},
        {"size", kDefSize},
        {"sizeScale", kImportSizeScale},   // #13536: 器物同款(面板10≈
                                          // 木箱默认25px@1080)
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
    if (out.contains("error")) return fail("register_type failed");
    int ty = out.value("type", -1);
    for (int i = 0; i < nVar; ++i) {
        // merge=单变体(预设名); 非merge=逐模型变体
        const std::string &vn = rec.merge ? rec.presetName : rec.items[i].name;
        nlohmann::json rv = {{"type", ty},
                             {"id", rec.ident + "_" + std::to_string(i + 1)},
                             {"cn", vn},
                             {"en", vn}};
        out = nlohmann::json::object();
        fccrpc::rpcParticle("register_variant", rv, out);
        if (out.contains("error")) return fail("register_variant failed");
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
        // merge消费items[0](全模型清单, variant 0=唯一变体); 各项variant
        // 一律0 — 写序号会超出variants=1容量(语义对齐防回归)
        mtp["merge"] = true;
        for (const auto &itm : rec.items)
            mtp["items"].push_back({{"model", itm.model},
                                    {"tex", itm.tex},   // A4: 组键随传
                                    {"variant", 0}});
    } else {
        for (size_t i = 0; i < rec.items.size(); ++i)
            mtp["items"].push_back({{"model", rec.items[i].model},
                                    {"tex", rec.items[i].tex},   // A4: 组键随传
                                    {"variant", (int)i}});
    }
    out = nlohmann::json::object();
    fccrpc::rpcParticle("model_to_particle", mtp, out);
    // ok=false 无 error = relayout 挂起(动态槽声明触发 owner 全量重建)
    // — 等待路径补 retry 标记供 importRetryLoop 判定(与旧lua语义同)
    if (out.contains("error") || !out.value("ok", false)) {
        fail("model_to_particle failed");
        if (out.value("relayout", false) &&
            err.find("retry") == std::string::npos)
            err += " (relayout retry)";
        return false;
    }
    return true;
}

// 幂等重试环(粒子/owner未就绪=按旧lua语义0.5s重试, 上限60s)
static void importRetryLoop(ImportRecord rec) {
    std::string err;
    bool ok = false;
    for (int i = 0; i < 120; ++i) {
        if (runImportRegistration(rec, err)) { ok = true; break; }
        bool retryable = err.find("not ready") != std::string::npos ||
                         err.find("retry") != std::string::npos ||
                         err.find("relayout") != std::string::npos;
        if (!retryable) break;
        Sleep(500);
    }
    // #2766: 终态落账 — 成功集驱动tickImports派生预设按钮; 失败集供
    // UI线程toast一次(showToast非线程安全, 后台线程禁直调)
    {
        std::lock_guard<std::mutex> lk(s_importsMtx);
        if (ok) {
            s_regOk.insert(rec.ident);
            s_regFail.erase(rec.ident);
        } else {
            s_regFail[rec.ident] = err;
        }
    }
    if (!ok)
        dbgPrint("[particle_import] 直调注册失败 %s: %s\n",
                 rec.ident.c_str(), err.c_str());
}

// 启动重放+预设按钮派生(向导渲染每帧驱动; 面板关闭也要跑)
static void tickImports() {
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        std::lock_guard<std::mutex> lk(s_importsMtx);
        loadImportsJson();   // 空串=空表(静默)
    }
    bool dirty = false;
    {
        std::lock_guard<std::mutex> lk(s_importsMtx);
        for (auto &r : s_imports) {
            if (!r.started) {   // 启动重放单次launch(后台幂等重试环)
                r.started = true;
                ImportRecord copy = r;
                fcc::threads::spawn("particle/import-retry", [copy] { importRetryLoop(copy); });   // #3115 命名注册
                continue;
            }
            // #2766: 向导导入的终态错误toast一次(重放静默走日志) —
            // showToast仅UI线程安全, 由本tick代发
            if (r.wizard && s_regFail.count(r.ident)) {
                r.wizard = false;
                // (#2893) 错误详情动态 → 稳定身份键
                g_viewer.showToast(std::string(TR("导入失败")) + ": " +
                                       s_regFail[r.ident],
                                   5.0, kToastColReloadFail, "导入失败");
            }
            if (r.presetAdded) continue;
            // #2766: 注册全链成功才派生预设 — 半链失败(类型在而mesh/贴图
            // 未传)的按钮点击=空mesh粒子不可见
            if (!s_regOk.count(r.ident)) continue;
            int ty = ParticleRegistry::instance().typeByName(r.ident);
            if (ty < 0) continue;
            r.presetAdded = true;
            if (!g_particleUI) continue;
            ParticleSettings s{};             // 与旧lua流程同构(面板可调, 预设携带)
            s.selectedType = ty;
            s.selectedTypeName = r.ident;
            s.paramSize = kDefSize;
            s.paramLife = kDefLife;
            s.vfxA = r.density;
            if (g_particleUI->addImportedPreset(r.presetName.c_str(), s) >= 0) {
                dirty = true;
                if (r.wizard) {   // 风主令15:27语义: 预设真正就绪时提示
                    r.wizard = false;
                    // (#2893) 预设名动态 → 稳定身份键
                    g_viewer.showToast(
                        std::string(TR("导入完成 — 预设按钮已加入列表")) +
                            ": " + r.presetName,
                        3.5, kToastColReloadOk, "导入完成 — 预设按钮已加入列表");
                }
            }
        }
    }
    if (dirty) settingsSave();
}


// ── 密度活接持久化防抖: pending静默>1.2s → 重写CFG density行 + 装载 ──
static double monoSec() {   // steady_clock 单调秒(#3319 refine3 项22e)
    return std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
static void flushDensityPending() {
    std::string path;
    float rho = 0;
    {
        std::lock_guard<std::mutex> lk(s_densMtx);
        if (s_densPending.empty()) return;
        double now = monoSec();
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
    FILE *fp = fcc::wfopen(fs::u8path(path).wstring().c_str(), L"rb");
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
    fp = fcc::wfopen(fs::u8path(path).wstring().c_str(), L"wb");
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
        s_densPending[key] = {density, monoSec()};
    }
}

// 按ident删除导入记录并落盘; 无匹配=空操作
// #2480: 安装版副本(res/import/<ident>/ 模型+依赖)随记录整目录移除 —
// 目录名与 ident 精确匹配才删目录(防手改 json 的误删); res/import/ 下
// 其他手工路径仅删文件本身; 非安装版原路径不动。
void importRemoveRecord(const std::string &ident) {
    if (ident.empty()) return;
    std::lock_guard<std::mutex> lk(s_importsMtx);
    for (auto it = s_imports.begin(); it != s_imports.end(); ++it) {
        if (it->ident != ident) continue;
        {
            fs::path p = fs::u8path(it->path);
            fs::path impRoot =
                fs::u8path(impExeDirUtf8()) / "res" / "import";
            std::string parent = impNormPath(p.parent_path());
            std::error_code ec;
            if (parent == impNormPath(impRoot / fs::u8path(ident)))
                fs::remove_all(p.parent_path(), ec);
            else if (parent.rfind(impNormPath(impRoot) + "/", 0) == 0)
                fs::remove(p, ec);
        }
        s_imports.erase(it);
        s_regOk.erase(ident);      // #2766: 终态账随记录清理
        s_regFail.erase(ident);
        saveImportsJson();
        dbgPrint("[particle_import] 删除导入记录 %s\n", ident.c_str());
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

        // 全选/反选 (风主令 15:24)。⚠###ID后缀必须拼在TR()外 — i18n译
        // 文不含后缀, TR("全选###id")译文丢后缀=模型/动画两组按钮同label
        // → ImGui ID冲突报错(#2766)
        if (ImGui::Button((std::string(TR("全选")) + "###impall").c_str()))
            for (auto &m : s_wiz.models) m.sel = true;
        ImGui::SameLine();
        if (ImGui::Button((std::string(TR("反选")) + "###impinv").c_str()))
            for (auto &m : s_wiz.models) m.sel = !m.sel;
        ImGui::SameLine();
        // #2432风主令16:04: 合并勾选 — 所选模型合并为一个mesh导入(图集+UV
        // 重映射); 勾选时骨骼动画禁用(多骨架蒙皮无法合并, 强制静态)
        int selNow = 0;
        for (auto &m : s_wiz.models) if (m.sel) selNow++;
        ImGui::BeginDisabled(selNow < 2);
        ImGui::Checkbox((std::string(TR("合并")) + "###impmerge").c_str(),
                        &s_wiz.mergeMesh);
        ImGui::EndDisabled();
        if (s_wiz.mergeMesh && ImGui::IsItemHovered())
            uiTip("%s", TR("合并=所选模型拼为一个mesh导入(跨材质自动图集)\n骨骼动画合并后不可用, 将以静态导入"));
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
            if (ImGui::Button((std::string(TR("全选")) + "###imanall").c_str()))
                s_wiz.animSelMask = allMask;
            ImGui::SameLine();
            if (ImGui::Button((std::string(TR("反选")) + "###imaninv").c_str()))
                s_wiz.animSelMask ^= allMask;
            ImGui::SameLine();
            if (ImGui::Button((std::string(TR("无动画")) + "###imannone").c_str()))
                s_wiz.animSelMask = 0;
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
                uiTip("%s", TR("多选骨骼动画clip; 首个选中clip=导入自动播放; 全不选=静态bind pose"));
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
                if (m.sel) rec.items.push_back({m.idx, m.name, m.tex});
            rec.animMask = rec.merge ? 0 : s_wiz.animSelMask;  // 合并=静态
            rec.wizard = true;   // 本次会话向导导入(tick终态toast)
            // #2480: 安装版模型资产复制到 res/import/<ident>/(失败报错
            // 中止导入, 不静默回退原路径 — 副本自包含是重打包/分享前提)
            std::string copyErr;
            if (!impCopyAssets(rec, s_wiz.models, copyErr)) {
                // (#2893) 错误详情动态 → 稳定身份键
                g_viewer.showToast(
                    std::string(TR("导入失败: 模型文件复制到安装目录失败")) +
                        ": " + copyErr,
                    5.0, kToastColReloadFail, "导入失败: 模型文件复制到安装目录失败");
            } else {
                {
                    std::lock_guard<std::mutex> lk(s_importsMtx);
                    bool rep = false;
                    for (auto &r : s_imports)
                        if (r.ident == rec.ident) { r.items = rec.items;
                            r.path = rec.path; r.presetName = rec.presetName;
                            r.merge = rec.merge; r.animMask = r.animMask;
                            r.wizard = true; r.presetAdded = false;
                            rep = true; break; }
                    if (!rep) s_imports.push_back(rec);
                    s_regOk.erase(rec.ident);    // 重导入: 终态账重置
                    s_regFail.erase(rec.ident);
                    saveImportsJson();
                }
                fcc::threads::spawn("particle/import-retry-rec", [rec] { importRetryLoop(rec); });   // #3115 命名注册
                // 风主令15:27: 导入完成直接关向导; 成功/失败toast改由
                // tickImports在注册终态落定后弹出(#2766: 预设就绪才报完成)
                s_wiz.open = false;
                s_wiz.phase = 0;
                ImGui::CloseCurrentPopup();
            }
        }
        if (!canImport) ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button((std::string(TR("取消")) + "###impcancel").c_str())) {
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
    fcc::threads::spawn("particle/import-dialog", dialogThread);   // #3115 命名注册（模态未结束则超时detach）
}
}  // namespace particles
