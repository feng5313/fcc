// ============================================================================
// shader_manager — 实现
// ============================================================================
#include "crt_safe.h"
#include "shader_manager.h"
#include "log.h"
#include "self_installer.h"  // 安装程序版 shader 根目录钩子
#include "fpk.h"
#include "cache_paths.h"

#include <cstdio>
#include <cctype>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <mutex>
#include <atomic>
#include <algorithm>
#ifdef _WIN32
#include <sys/stat.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace shaderMgr {

namespace {

struct ShaderEntry {
    std::string relPath;      // 规范化 (正斜杠)
    std::string fsPath;       // 实际文件系统路径 (正斜杠)
    // 逻辑组名集合 (#10138: 单值→多组 — vs_full 被 sky+ocean 共享、
    // vs_top_left 被 ripples+sway+ornament 共享, 文件变化须派发全部
    // 消费组重建; getSource 每次调用追加登记归属)
    std::set<std::string> groups;
    std::string content;      // 缓存内容 (展开#include后, NUL 结尾由 c_str 保证)
    uint64_t mtime = 0;       // 上次 stat 的 mtime (100ns)
    int64_t size = -1;        // 上次 stat 的 size
    bool loaded = false;      // 是否已成功读盘
    bool dirty = false;       // poll 检测到变化待重建
    // Lua 注入拼接缓存: 签名=(injectGenApplied, contentGenApplied)
    // 任一变化 → getSource 时重新扫描标记行并拼接
    std::string injected;     // 拼接后内容 (无标记文件=空)
    unsigned injectGenApplied = 0;
    unsigned contentGenApplied = 0;
    bool injectScanned = false;   // 已确认无标记行 (避免每 getSource 全文扫描)
    bool injectDirty = false;     // 注入变化待重建 (独立于文件 mtime)
    // 本轮待报事件的内容变化文件 (pollEvents收集后清除)
    bool contentChanged = false;
    // last-good 服役标记 — serveLastGood(true) 期间本 entry 的
    // content 被快照内容覆盖(驱动GLCache必热); disengage 时重读
    // 真实源码并标 dirty 走热重载后台换装。mtime/size 始终记录真实文件
    // → 服役期 detectLocked 不会误派发。
    bool servedStale = false;
    // 展开时使用的激活集代数 (≠g_activeTypeGen → getSource 按需重展开)
    unsigned activeTypeGenApplied = 0;
    // #include 依赖 (common库): 展开时引用的文件 (含递归), 热重载需检测
    struct Dep {
        std::string relPath;
        std::string fsPath;
        uint64_t mtime = 0;
        int64_t size = -1;
        uint64_t hash = 0;    // 依赖文件原始字节哈希 (#3133 内容寻址复核)
    };
    std::vector<Dep> deps;
    // 主文件原始字节哈希 (展开前, #3133): mtime/size 相同但内容变(同长度
    // 替换、工具保持mtime、git revert 等长回退) 时唯一可靠的变更判据
    uint64_t rawHash = 0;
};

// FNV-1a 64位 — 与 dx11 shaderCacheHashOf 同族哈希, 用于源内容复核
static uint64_t fnv1aBytes(const char* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < n; i++) { h ^= (uint8_t)p[i]; h *= 0x100000001b3ULL; }
    return h;
}

struct GroupEntry {
    std::string name;
    RebuildFn fn = nullptr;
    void* userdata = nullptr;
};

std::mutex g_mutex;
std::map<std::string, ShaderEntry> g_entries;   // key = relPath (规范化)
std::map<std::string, GroupEntry> g_groups;     // key = 组名
std::string g_root;                             // shader 根目录 (正斜杠)
bool g_inited = false;
// (#2560) 已安装布局 shader 源码 VFS-only 模式 — 安装版 shaders 全部由
// fpk/res.fpk 承载; 安装目录磁盘 {exe}/res、{exe}/shaders 是旧布局部署/
// 调试残缺快照残留, "磁盘优先+VFS逐文件回退"会产生旧宿主+新include的
// 版本混杂(xin UHD620 安装 gen: vs_particle_mesh undeclared paperFlatW)。
// true=statFile/readFileUtf8/dirExists 跳过磁盘分支, 源码 IO 只认包内
// (自洽版本单元)。initLocked→locateRoot 一次性置位, 之后只读(无竞争)。
bool g_vfsOnly = false;
// 粒子类型模块激活集 (#10646 编译时间优化): 非空时, particle/type/ 目录下
// basename 未命中的 #include 不展开(输出空行占位, 不记依赖) — 编译量从
// 全类型降到场景实际类型。空集=全包含(gen 预热/开发默认, 等价拆分前行为)。
std::set<std::string> g_activeTypeFiles;
unsigned g_activeTypeGen = 0;   // 激活集变化代数 → entry 按需重展开
// 粒子域前缀(res/shaders 下; #10086 GL链清除后DX11唯一) — LKG快照过滤/
// 注入snippet目录的单一事实源。
static const char kParticleDirPrefix[] = "hlsl/particle/";
static const char kInjectExt[] = ".hlsl";      // 注入snippet文件扩展
// last-good 快照服役开关 (g_mutex 保护) — true 期间 GL粒子域源码
// 加载后用快照内容覆盖(见 reloadEntryLocked)。
bool g_serveLastGood = false;
std::atomic<unsigned> g_version{0};
int g_reloadCount = 0;
double g_lastPollTime = 0.0;
// (#3133) 源内容哈希复核节流戳 — mtime/size 判据漏检等长内容变化, 见 detectLocked
double g_contentVerifyAt = 0.0;
// pollEvents 去抖/冷却状态 (g_mutex 保护)
double g_evtQuietUntil = 0.0;      // 变化静默窗口截止 (每次新变化顺延)
double g_evtCooldownUntil = 0.0;   // 触发后冷却截止 (10s, 期间新变化保持dirty)
double g_evtLastPoll = 0.0;        // pollEvents 独立节流 (250ms)
unsigned g_evtLastInjectGen = 0;   // 上轮观察到的注入代数 (前进=新活动顺延静默窗)

// Lua 注入表: hook名 → GLSL/HLSL 代码 (整行替换源文件中的
// "@LUA_INJECT:hook" 标记行; 未注册 hook 保留标记行=无害注释)
// 多属主注入 — hook → (owner id → 代码)。各扩展/脚本独立槽位,
// 拼接按 owner 名字典序(确定性; 各注入体自身按 type/变体守卫作用域,
// 同hook多注入并存语义安全(如鱼缸扩展与未来其他属主)。空id ""=legacy单槽。
std::map<std::string, std::map<std::string, std::string>> g_injects;
unsigned g_injectGen = 0;                       // 注入代数 (每次实际变化 +1)
unsigned g_inflightInjectGen = 0;               // 已投递待编译的注入代数
                                                 // (pollHotReload投递回调前置位;
                                                 // clearInjectDirtyIfUnchanged对账后清)
// #9628: 扩展着色器编译状态 — owner维度待编译跟踪。
// setLuaInject实际变更时记录 pendingGen=新代数; 注入版重编译成功对账清除
// (clearInjectDirtyIfUnchanged); 编译失败(keepDirty)保留=watcher自动重试期
// 状态持续"编译中"。callers=owner→提交脚本路径(lua宿主_caller注入,
// 设置页扩展行按包目录前缀归属)。
std::map<std::string, unsigned> g_ownerPendingGen;
std::map<std::string, std::string> g_ownerCaller;
std::string g_injectsJson;                      // 诊断快照 (每次调用重建: inflightGen须实时)
unsigned g_contentGen = 0;                      // 内容代数 (任一文件重载成功 +1)
unsigned g_fpkGenSeen = 0;                      // 上次 detect 见到的 fpk 映射代数
// base-first: 抑制期注入拼接按"无注入"处理 — initParticleUI
// 编出的基础版程序源指纹恒定(不随lua注入内容漂移), NV驱动GLCache恒热
// (~35ms/程序), lua注入冷编译(5~10s/程序)移到热重载后台线程adopt换装。
static std::atomic<bool> g_injectSuppressed{false};
// (#2613) 装载期注入批量屏障 — 扩展/启动脚本装载是"一批"注入注册
// (fish.lua 逐个 set_inject, 重脚本注册间隔可超 watcher 0.25s 静默窗)。
// 无屏障时 watcher 在任意部分注册态收组重建 → getSource 拼出中间态源
// → 内容寻址键不在安装期 gen 预编译集(gen 只编 base/全注入两态) →
// 首跑现场冷编译 727KB 大核卡死(#2613 根因)。屏障期间:
// - setLuaInject/setInjectSuppressed/forceInjectRebuild 只改状态, 不推进
//   g_injectGen、不标 injectDirty → 拼接签名冻结=装载进入时状态;
// - applyInjectsLocked 用 g_injectsFrozen 快照拼接(防装载期文件热重载
//   contentGen++ 触发的重拼读到半注册实时表);
// - endInjectBatch 原子收口: 代数+1 + 全部含标记行 entries 标 dirty
//   (=forceInjectRebuild 语义) → 下一轮 watcher 以"全部 hook 就绪"终态
//   重建(=gen inject_full 预编译键, 磁盘 HIT 零编译)。
// 嵌套计数, 最外层 begin 冻结快照 / 最外层 end 统一收口。
static int g_injectBatch = 0;                  // g_mutex 保护
static bool g_injectBatchDirty = false;        // 屏障期间是否有注入状态变化
static std::set<std::string> g_injectBatchOwners;  // 屏障期间提交过的 owner
static std::map<std::string, std::map<std::string, std::string>> g_injectsFrozen;
// (#2613) 最近一次注入活动时刻(单调秒) — setLuaInject 实际变更(含batch
// 分支)与 endInjectBatch 收口时刷新。watcher 派发注入重建前判
// injectQuietForMs(): 未静止(如 blockai 等非 lua 通道的运行期逐 hook
// 注入序列)则顺延, 合并多 hook 为一次终态重建 — 杜绝半注册中间态源
// 进编译管线(键漂移=首跑现场冷编译根因; lua 装载屏障之外的通用防线)。
static double g_lastInjectActivity = 0.0;      // g_mutex 保护
static const char kInjectTag[] = "@LUA_INJECT:";
// 形如标记但尾部有其它内容(如注释散文)的行 → 拒绝注入 + 报警去重。
// key=relPath, value=上次报警的行内容 (同行不重复刷日志)
std::map<std::string, std::string> g_markerWarned;
// 诊断 — 已被真标记行接线的 hook 名 (供 getLuaInjectsJson 报告"未接线")
std::set<std::string> g_markerMatched;

// ---------------------------------------------------------------- 注入标记判定
// shader_manager.h 的契约: 标记行=**整行**, 形如 `// @LUA_INJECT:hookName`。
// 严禁用 `line.find(kInjectTag)` 行内子串查找 — **注释里提到的
// 标记字面**(如 `// @LUA_INJECT:vs_type_deform 置位(可选...)` 这类说明文字)
// 会被当成真标记 → 注入代码被插到错误位置(main() 之外/声明区) →
// 局部变量全 undefined → **整个 mesh program 编译失败**(而"编译失败保留旧
// program"机制让画面只静默不变, 极难排查)。
// 判定规则(严格化, 与文档契约一致):
//   ① 行首(跳过空白)必须是 "//"; ② 其后(跳过空白)紧跟 kInjectTag;
//   ③ hook 名之后**只允许空白**(整行就是标记, 不得有散文尾巴);
//   ④ hook 名非空。
// ③不满足时记 malformed=true (调用方保留原行并报警, 不静默)。
static bool matchInjectMarker(const std::string& line, std::string* hookOut,
                              bool* malformed) {
    *malformed = false;
    const size_t tagLen = sizeof(kInjectTag) - 1;
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i + 1 >= line.size() || line[i] != '/' || line[i + 1] != '/') return false;
    i += 2;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (line.compare(i, tagLen, kInjectTag) != 0) return false;
    size_t b = i + tagLen;
    size_t en = b;
    while (en < line.size() && (unsigned char)line[en] > ' ') ++en;
    if (en == b) return false;                    // 无 hook 名
    size_t k = en;
    while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) ++k;
    if (k != line.size()) *malformed = true;      // 尾部有散文 → 不是真标记
    hookOut->assign(line, b, en - b);
    return true;
}

// ---------------------------------------------------------------- 注入拼接
// 扫描 entry.content 中的 "@LUA_INJECT:hook" 标记行, 整行替换为注册代码,
// 结果缓存进 e.injected。签名=(g_injectGen, g_contentGen) — 文件热重载或
// 注入更新任一变化都会重新拼接; 无标记行文件记 injectScanned 零后续开销。
// 调用方必须持有 g_mutex。
static void applyInjectsLocked(ShaderEntry& e) {
    if (!e.loaded) return;
    if (e.injectGenApplied == g_injectGen && e.contentGenApplied == g_contentGen)
        return;   // 签名命中: 拼接缓存有效
    e.injectGenApplied = g_injectGen;
    e.contentGenApplied = g_contentGen;
    e.injected.clear();
    e.injectScanned = false;
    // (#2613) 批量屏障期间用冻结快照 — 半注册实时表禁止进入拼接
    // (装载期文件热重载 contentGen++ 触发的重拼也只见装载前状态)。
    const auto& injects = (g_injectBatch > 0) ? g_injectsFrozen : g_injects;
    // base-first: 抑制期按无注入拼接(基础版指纹恒定, 驱动缓存恒热)
    if (injects.empty() ||
        g_injectSuppressed.load(std::memory_order_relaxed))
        return;
    if (e.content.find(kInjectTag) == std::string::npos) {
        e.injectScanned = true;   // 该文件无任何标记行
        return;
    }
    std::string out;
    out.reserve(e.content.size() + 1024);
    size_t pos = 0;
    bool lastNl = true;
    // 跟踪 GLSL 预处理器行号状态(#line 指令
    // 改写驱动行号), 注入体替换标记行后插 "#line <标记行+1>" 恢复主文件行号
    // → 驱动 infoLog 报回源文件真实行号(注入体自身错误报注入体行号, 由
    // 前置 "#line 1" 起算)。curLine=当前源行的呈现行号(驱动视角)。
    int curLine = 1;
    while (pos < e.content.size()) {
        size_t eol = e.content.find('\n', pos);
        if (eol == std::string::npos) eol = e.content.size();
        std::string line = e.content.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // 解析本行是否为 "#line N" 指令(允许前导/#后空白), 是则
        // 本行输出后驱动行号状态改为 N, 否则 +1。
        bool isLineDir = false;
        int directiveLine = 0;
        {
            size_t i = 0;
            while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) i++;
            if (i < line.size() && line[i] == '#') {
                size_t j = i + 1;
                while (j < line.size() && (line[j] == ' ' || line[j] == '\t')) j++;
                if (line.compare(j, 4, "line") == 0) {
                    size_t k = j + 4;
                    while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) k++;
                    if (k < line.size() && line[k] >= '0' && line[k] <= '9') {
                        isLineDir = true;
                        int v = 0;
                        while (k < line.size() && line[k] >= '0' && line[k] <= '9') {
                            v = v * 10 + (line[k] - '0');
                            k++;
                        }
                        directiveLine = v;
                    }
                }
            }
        }
        // 严格标记判定(见 matchInjectMarker) — 拒绝"注释里的标记字面"
        std::string hook;
        bool malformed = false;
        bool isMarker = matchInjectMarker(line, &hook, &malformed);
        if (isMarker && malformed) {
            // 形如标记但有尾随内容: 拒绝注入(否则注入代码会插到错误作用域 →
            // 整 program 编译失败且画面静默不变); 报警不静默(同文件同行去重)。
            auto& last = g_markerWarned[e.relPath];
            if (last != line) {
                last = line;
                LOGW("[shader] 忽略疑似注入标记行(尾随内容非空, 应为整行 "
                     "// @LUA_INJECT:hook): %s : %s",
                     e.relPath.c_str(), line.c_str());
            }
            isMarker = false;
        }
        if (isMarker) {
            auto it = injects.find(hook);
            if (it != injects.end()) {
                // 多属主按 owner 名字典序拼接 (确定性)。
                // 空串槽跳过。
                for (const auto& ov : it->second) {
                    if (ov.second.empty()) continue;
                    if (!lastNl) out += '\n';
                    out += "#line 1\n";   // 注入体行号从1起算
                    out += ov.second;           // 标记行 → 注入代码
                    lastNl = ov.second.back() == '\n';
                    if (!lastNl) { out += '\n'; lastNl = true; }
                    // 标记行(呈现行号curLine)被注入体替换, 其后主文件
                    // 行恢复为 curLine+1 — 无此指令则后续报错行号全部偏移。
                    out += "#line " + std::to_string(curLine + 1) + "\n";
                }
            }
            if (it == injects.end() || it->second.empty()) {
                if (!lastNl) out += '\n';  // (#2613) 补换行 — 与注入体/普通行分支一致, 防"普通行后紧跟未注册标记行"吞行
                out += line;            // hook 未注册: 保留原标记行(注释)
                lastNl = false;
            }
            g_markerMatched.insert(hook);   // 诊断 — 该 hook 已接线
            e.injectScanned = true;
            curLine += 1;   // 标记行占一行
        } else {
            if (!lastNl) out += '\n';
            out += line;
            lastNl = false;
            curLine = isLineDir ? directiveLine : curLine + 1;
        }
        pos = (eol < e.content.size()) ? eol + 1 : eol;
    }
    if (out.empty() || out.back() != '\n') out += '\n';
    e.injected = std::move(out);
}

// ---------------------------------------------------------------- 路径定位
static bool dirExists(const std::string& utf8Dir) {
    if (!g_vfsOnly) {
#ifdef _WIN32
        int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Dir.c_str(), -1, nullptr, 0);
        if (wlen > 0) {
            std::wstring w(wlen, 0);
            MultiByteToWideChar(CP_UTF8, 0, utf8Dir.c_str(), -1, w.data(), wlen);
            DWORD a = GetFileAttributesW(w.c_str());
            if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY))
                return true;
        }
#endif
    }
    // (#2560) 纯包内判定(原 vfsDirExists 组合含 exeJoin/diskResOf 多级磁盘
    // 探测 = 残留遮蔽包内的混杂路径) — shader 域的磁盘来源只有 g_root 一
    // 种形态, 多级磁盘探测无意义。
    return fpk::dirExists(utf8Dir);
}

// (#2560) 磁盘直查(不走 VFS 回退) — 已安装布局判定专用
static bool diskFileExistsNoVfs(const std::string& utf8Path) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring w(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, w.data(), wlen);
    DWORD a = GetFileAttributesW(w.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return ::stat(utf8Path.c_str(), &st) == 0 && !S_ISDIR(st.st_mode);
#endif
}

// (#2560) 已安装布局判定 — 安装目录有卸载器/安装清单(判据同
// self_installer 打包收集/updater/particle_import)。该布局的 shaders
// 全部由 fpk/res.fpk 承载, 磁盘 {exe}/res、{exe}/shaders 视为残留。
static bool installedLayoutDisk(const std::string& exeDirUtf8Slash) {
    if (exeDirUtf8Slash.empty()) return false;
    return diskFileExistsNoVfs(exeDirUtf8Slash + "/uninstall_manifest.txt") ||
           diskFileExistsNoVfs(exeDirUtf8Slash + "/uninstall.exe");
}

static std::string exeDirUtf8() {
#ifdef _WIN32
    wchar_t wexe[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, wexe, MAX_PATH * 2);
    if (n == 0 || n >= MAX_PATH * 2) return std::string();
    std::wstring ws(wexe);
    size_t pos = ws.find_last_of(L'\\');
    if (pos == std::wstring::npos) return std::string();
    std::wstring dir = ws.substr(0, pos);
    int len = WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return std::string();
    std::string out(len - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, out.data(), len, nullptr, nullptr);
    return out;
#else
    return std::string();
#endif
}

static void normalizeSlashes(std::string& s) {
    for (auto& c : s)
        if (c == '\\') c = '/';
}

// 定位 shader 根目录。优先级: 安装程序版尾部提取目录 →
// exe\shaders (安装/POST_BUILD) → exe\..\..\res\shaders (dev) → res\shaders (cwd)
// (#2424) 完整优先两轮: 向上探测的 <ancestor>/res/shaders 可能命中残缺
// res 快照(历史部署残留, 仅部分子目录的旧 shaders) → dev 读到旧源。
// 第一轮要求 <ancestor>/res 完整(fcc.jpg 实存), 全无再宽松回落。
static bool statFile(const std::string& utf8Path, uint64_t& mtime,
                     int64_t& size);
static bool resShadersComplete(const std::string& ancestor) {
    uint64_t mt;
    int64_t sz;
    return statFile(ancestor + "/res/fcc.jpg", mt, sz);
}
static std::string locateRoot() {
    // 安装程序版 — 从 exe 尾部文件表提取 shaders/** 到临时目录
    {
        std::string hooked = selfinst::hookShaderRoot();
        if (!hooked.empty() && dirExists(hooked)) return hooked;
    }
    std::string exe = exeDirUtf8();
    if (!exe.empty()) normalizeSlashes(exe);
    // (#2560) 已安装布局: 磁盘 {exe}/res、{exe}/shaders 是旧布局部署/残缺
    // 快照残留(与包内逐文件混杂根源) → 磁盘探测一律跳过, 源码只认包内。
    const bool installed = installedLayoutDisk(exe);
    if (!exe.empty()) {
        // 开发树项目res**优先** — 项目 res(若有)直接生效+热重载;
        // 安装版无项目res回退exe/shaders不受影响。
        // 逐级向上探测 <ancestor>/res/shaders (≤4级, 覆盖 build/Release、
        // build/RelWithDebInfo、build、自定义多级布局; 若只退固定一级,
        // VS 两级布局 build/Release 下会错位 — 项目res永不命中, 开发树
        // 一直读exe旁陈旧shaders副本), 安装版(各级无项目res)自然回退
        // exe/shaders。
        for (int pass = 0; pass < 2; pass++) {
            bool strict = (pass == 0);
            std::string dir = exe;
            for (int up = 0; up < 4 && !dir.empty(); up++) {
                size_t p = dir.find_last_of('/');
                if (p == std::string::npos) break;
                dir = dir.substr(0, p); // 向上一级
                if (dir.empty()) break;
                std::string cand = dir + "/res/shaders";
                if (strict ? (dirExists(cand) && resShadersComplete(dir))
                           : dirExists(cand))
                    return cand;
            }
        }
        std::string cRes = exe + "/res/shaders";
        if (!installed && dirExists(cRes)) return cRes;
        std::string c1 = exe + "/shaders";
        if (!installed && dirExists(c1)) return c1;
    }
    // cwd res/shaders — cwd 常为安装目录, 同源残留同防
    if (!installed && dirExists("res/shaders")) return "res/shaders";
    if (fpk::vfsDirExists("res/shaders")) {
        if (installed) {
            // 包内自洽版本单元: 绝对 VFS 域路径(toVirtKey 剥 exeDir 命中
            // "res/shaders/..."), 源码 IO 跳磁盘(残留存在与否都无混杂)
            g_vfsOnly = true;
            return exe + "/res/shaders";
        }
        return "res/shaders";
    }
    return std::string();
}

// ---------------------------------------------------------------- stat/read
static bool statFile(const std::string& utf8Path, uint64_t& mtime, int64_t& size) {
    if (!g_vfsOnly) {
#ifdef _WIN32
        int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0);
        if (wlen > 0) {
            std::wstring w(wlen, 0);
            MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, w.data(), wlen);
            WIN32_FILE_ATTRIBUTE_DATA fa;
            if (GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &fa) &&
                !(fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                ULARGE_INTEGER ul;
                ul.HighPart = fa.ftLastWriteTime.dwHighDateTime;
                ul.LowPart = fa.ftLastWriteTime.dwLowDateTime;
                mtime = ul.QuadPart;
                size = ((int64_t)fa.nFileSizeHigh << 32) | (int64_t)fa.nFileSizeLow;
                return true;
            }
        }
#else
        struct stat st;
        if (stat(utf8Path.c_str(), &st) == 0 && !S_ISDIR(st.st_mode)) {
            mtime = (uint64_t)st.st_mtime * 10000000ULL;
            size = st.st_size;
            return true;
        }
#endif
    }
    // (#2560) 纯包内回退(原 vfsStat 组合含 exeJoin/diskResOf 多级磁盘
    // 探测 = 安装目录残留遮蔽包内的混杂路径) — 绝对路径由 toVirtKey 剥
    // exeDir 前缀命中包内键。
    int64_t mt = 0, sz = 0;
    if (!fpk::stat(utf8Path, mt, sz)) return false;
    mtime = (uint64_t)(mt + 11644473600LL) * 10000000ULL;
    size = sz;
    return true;
}

// (#3928) 源读入换行归一化 CRLF→LF — 内容寻址键的字节稳定性前提。
// 包内主文件与 #include 子文件换行风格不统一(实测 cs_phys_pre.hlsl CRLF
// + physics/*.hlsl LF), 而 applyInjectsLocked 拼接路径逐行剥 '\r' 输出 LF
// → 同一逻辑源 base 形态(e.content 原样)与拼接形态(e.injected 全 LF)
// 字节不同 → 键必不同: gen 预编 base 键, 运行期注入版/部分注入态走拼接
// 键 → 安装版首启冷编译。读入即归一化, 两形态恒同字节同键。
static void normalizeSourceNewlines(std::string& s) {
    if (s.find('\r') == std::string::npos) return;
    size_t w = 0;
    for (size_t r = 0; r < s.size(); r++) {
        if (s[r] == '\r' && r + 1 < s.size() && s[r + 1] == '\n') continue;
        s[w++] = s[r];
    }
    s.resize(w);
}

// 磁盘直读 + 纯包回退 — 不受 g_vfsOnly 影响(用于非 shader 源域的本地
// 文件: last-good 快照目录/Lua注入snippet目录, 这些是磁盘缓存/扩展文件,
// VFS-only 模式不得跳过磁盘)。
static bool readFileUtf8Local(const std::string& utf8Path, std::string& out) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0);
    if (wlen > 0) {
        std::wstring w(wlen, 0);
        MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, w.data(), wlen);
        HANDLE h = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            out.clear();
            char buf[65536];
            DWORD rd = 0;
            while (ReadFile(h, buf, sizeof(buf), &rd, nullptr) && rd > 0)
                out.append(buf, rd);
            CloseHandle(h);
            normalizeSourceNewlines(out);
            return true;
        }
    }
#else
    FILE* fp = fcc::fileOpen(utf8Path.c_str(), "rb");
    if (fp) {
        out.clear();
        char buf[65536];
        size_t rd;
        while ((rd = fread(buf, 1, sizeof(buf), fp)) > 0) out.append(buf, rd);
        fclose(fp);
        normalizeSourceNewlines(out);
        return true;
    }
#endif
    std::vector<uint8_t> bytes;
    if (!fpk::read(utf8Path, bytes)) return false;
    out.assign((const char*)bytes.data(), bytes.size());
    normalizeSourceNewlines(out);
    return true;
}

static bool readFileUtf8(const std::string& utf8Path, std::string& out) {
    if (!g_vfsOnly) return readFileUtf8Local(utf8Path, out);
    // (#2560) VFS-only: shader 源码只认包内(安装目录磁盘残留防御)
    std::vector<uint8_t> bytes;
    if (!fpk::read(utf8Path, bytes)) return false;
    out.assign((const char*)bytes.data(), bytes.size());
    normalizeSourceNewlines(out);
    return true;
}

static double nowSec() {
#ifdef _WIN32
    static LARGE_INTEGER freq = {};
    LARGE_INTEGER c;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)freq.QuadPart;
#else
    return 0.0;
#endif
}

// ------------------------------------------------ last-good 快照 IO
// 快照目录: <cache>/shader_lkg/<relPath 同构镜像> (与 GL shader cache
// 同级 .cache 下, 随构建产物生命周期, 不污染仓库)。
// 写入采用 整集→tmp目录→换名 原子替换(防半新半旧混合集被下次启动服役 —
// cs_physics/cs_emit 的 SSBO struct 布局要求跨文件严格一致, 混合集=运行期
// 数据错配)。
static std::string utf8ToWide(const std::string& utf8, std::wstring& out) {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return "MultiByteToWideChar failed";
    out.assign(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, out.data(), wlen);
    if (!out.empty() && out.back() == L'\0') out.pop_back();
    return std::string();
}

static bool ensureDirRecursive(const std::string& utf8Dir) {
#ifdef _WIN32
    // #2126: 逐级创建 — 旧实现单级 CreateDirectoryW, 深层路径(如快照的
    // <tmp>/glsl/particle)因中间目录不存在 ERROR_PATH_NOT_FOUND →
    // snapshotLastGood 恒 "wrote 0/N", LKG 快照从未落盘。中间级失败
    // (已存在等)忽略, 由末级调用统一判定。
    std::wstring w;
    if (!utf8ToWide(utf8Dir, w).empty()) return false;
    for (size_t i = 1; i < w.size(); i++) {
        if (w[i] == L'\\' || w[i] == L'/')
            CreateDirectoryW(std::wstring(w, 0, i).c_str(), nullptr);
    }
    if (CreateDirectoryW(w.c_str(), nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
#else
    return mkdir(utf8Dir.c_str(), 0755) == 0 || errno == EEXIST;
#endif
}

static bool removeDirRecursive(const std::string& utf8Dir) {
#ifdef _WIN32
    std::wstring w;
    if (!utf8ToWide(utf8Dir, w).empty()) return false;
    // 递归删除: shlwapi PathIsDirectoryW + RemoveDirectoryW 只对空目录,
    // 深目录先枚举清空 (快照镜像源结构 <lkg>/glsl/particle/*.glsl, 手动枚举足够)
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((w + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.cFileName == std::wstring(L".") || fd.cFileName == std::wstring(L".."))
                continue;
            std::wstring child = w + L"\\" + fd.cFileName;
            DWORD attrs = fd.dwFileAttributes;
            if (attrs & FILE_ATTRIBUTE_READONLY)
                SetFileAttributesW(child.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
            if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
                std::string childU;
                int n = WideCharToMultiByte(CP_UTF8, 0, child.c_str(), -1,
                                            nullptr, 0, nullptr, nullptr);
                if (n > 0) {
                    childU.resize(n - 1);
                    WideCharToMultiByte(CP_UTF8, 0, child.c_str(), -1,
                                        childU.data(), n, nullptr, nullptr);
                    removeDirRecursive(childU);
                }
            } else {
                DeleteFileW(child.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return RemoveDirectoryW(w.c_str()) != 0 || GetLastError() == ERROR_FILE_NOT_FOUND;
#else
    std::string cmd = "rm -rf '" + utf8Dir + "'";
    return system(cmd.c_str()) == 0;
#endif
}

static bool writeFileUtf8(const std::string& utf8Path, const std::string& content) {
#ifdef _WIN32
    std::wstring w;
    if (!utf8ToWide(utf8Path, w).empty()) return false;
    HANDLE h = CreateFileW(w.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    bool ok = content.empty() ||
              WriteFile(h, content.data(), (DWORD)content.size(), &wr, nullptr);
    CloseHandle(h);
    return ok && (content.empty() || wr == (DWORD)content.size());
#else
    FILE* fp = fcc::fileOpen(utf8Path.c_str(), "wb");
    if (!fp) return false;
    size_t wr = content.empty() ? 0 : fwrite(content.data(), 1, content.size(), fp);
    fclose(fp);
    return wr == content.size();
#endif
}

// 快照基目录 (fccCacheDir()/shader_lkg)。不可用时返回空=功能关闭。
static std::string snapshotBaseDir() {
    std::string dir = fccCacheDir();
    if (dir.empty()) return std::string();
    normalizeSlashes(dir);
    return dir + "/shader_lkg";
}

// init 的加锁版本 (调用方已持有 g_mutex)
static void initLocked() {
    if (g_inited) return;
    g_inited = true;
    g_root = locateRoot();
    LOGD("[shaderMgr] root=%s\n", g_root.empty() ? "<NOT FOUND>" : g_root.c_str());
}

// ------------------------------------------------ #include 预处理展开
// GLSL/HLSL 均无跨文件函数库 → common/ 公共库由本管理器在加载时文本展开。
// 语法: 行首 #include "rel/path.glsl" — 路径相对 shader 根 (res/shaders)。
// 展开插入 #line 指令保编译错误行号可读 (include 内容从1计, 结束后恢复主文件行号)。
// 内容寻址编译缓存 (GL SHA-1 / HLSL FNV-1a) 以展开后源码为键 → common 文件变更
// → 主文件展开结果变 → hash 变 → 自动重编, 无需额外失效逻辑。
static const int kMaxIncludeDepth = 8;

// 解析 include 路径: 先按根目录相对, 不存在再按当前文件目录相对 (支持 ./ ../)
static std::string resolveInclude(const std::string& inc, const std::string& curRel) {
    std::string p = inc;
    normalizeSlashes(p);
    // 根目录相对
    {
        std::string fs = g_root + "/" + p;
        uint64_t mt; int64_t sz;
        if (statFile(fs, mt, sz)) return fs;
    }
    // 当前文件目录相对
    size_t slash = curRel.find_last_of('/');
    std::string dir = (slash == std::string::npos) ? std::string() : curRel.substr(0, slash);
    // 拼出与根一致的相对路径 (用于日志/依赖记录)
    for (int up = 0; up < 4 && !p.empty(); up++) {
        if (p.rfind("./", 0) == 0) { p = p.substr(2); continue; }
        if (p.rfind("../", 0) == 0) {
            p = p.substr(3);
            size_t s2 = dir.find_last_of('/');
            dir = (s2 == std::string::npos) ? std::string() : dir.substr(0, s2);
            continue;
        }
        break;
    }
    std::string rel = dir.empty() ? p : dir + "/" + p;
    std::string fs = g_root + "/" + rel;
    uint64_t mt; int64_t sz;
    if (statFile(fs, mt, sz)) return fs;
    return std::string();
}

// 展开 src 中的 #include 行。out 为结果; deps 收集全部被包含文件 (含递归);
// stack 为当前展开链 (循环检测)。depth 防过深递归。
// (#11678) activeTypes: 粒子类型模块过滤集 — nullptr=全量展开(忽略过滤,
// getSourceCopyFull/BaseFull 变体回退用); 非空=未命中 type/ 模块不展开。
static bool expandIncludes(const std::string& src, const std::string& curRel,
                           std::vector<ShaderEntry::Dep>& deps,
                           std::vector<std::string>& stack, int depth,
                           std::string& out,
                           const std::set<std::string>* activeTypes) {
    if (depth > kMaxIncludeDepth) {
        LOGW("[shaderMgr] ERROR #include nesting >%d in %s\n",
                 kMaxIncludeDepth, curRel.c_str());
        return false;
    }
    size_t pos = 0;
    int lineNo = 1;
    while (pos < src.size()) {
        size_t eol = src.find('\n', pos);
        if (eol == std::string::npos) eol = src.size();
        std::string line = src.substr(pos, eol - pos);
        size_t next = (eol < src.size()) ? eol + 1 : src.size();
        // 匹配: ^[ \t]*#include[ \t]+"path"[ \t]*$
        static const char* kPat = "#include";
        size_t h = line.find_first_not_of(" \t\r");
        if (h != std::string::npos && line.compare(h, 8, kPat) == 0) {
            size_t q1 = line.find('"', h + 8);
            size_t q2 = (q1 == std::string::npos) ? std::string::npos : line.find('"', q1 + 1);
            if (q1 == std::string::npos || q2 == std::string::npos) {
                LOGW("[shaderMgr] ERROR malformed #include in %s:%d\n",
                         curRel.c_str(), lineNo);
                return false;
            }
            std::string inc = line.substr(q1 + 1, q2 - q1 - 1);
            std::string incFs = resolveInclude(inc, curRel);
            if (incFs.empty()) {
                LOGW("[shaderMgr] ERROR #include \"%s\" not found (from %s:%d)\n",
                         inc.c_str(), curRel.c_str(), lineNo);
                return false;
            }
            // 粒子类型模块过滤: 激活集非空且本模块未激活 → 不展开。
            // 输出单空行占位 (include 行 1:1 替换, 行号零漂移), 不记依赖
            // (不在编译产物中, 变化无需热重载; 激活集切换由 gen 强制重展开)。
            // (#2597 A3) cs_emit宿主豁免: 发射7单元(hlsl/particle/cs_emit_*.hlsl)
            // 按类型特化恒全量编译自有片段(激活=运行时dispatch分组决策,
            // 非编译期过滤; 片段被裁=空片段宿主=行为错误) — 仅bb/mesh渲染族
            // (fs_/vs_particle*)仍走激活集过滤(P2/P3域)。
            // (#2597 B2) mesh渲染宿主(vs_mesh_*/fs_mesh_*)同豁免: 宿主经uber
            // (vs/fs_particle_mesh)间接include type/片段(curRel=uber非宿主),
            // 按展开栈识别宿主链 — 宿主per-type特化恒全量(激活=运行时draw
            // 选shader, 非编译期过滤)。
            // (#2597 B4) uber链退役激活集过滤 + 鱼族死片段物理剔除:
            //   ①uber(vs/fs_particle_mesh自身编译, 无宿主栈)恒全量展开
            //     (mega残=动态类型+beh17/18, 激活集=运行时draw决策;
            //     场景无关单一版本=激活集变化不再重编209KB注入版uber);
            //   ②鱼族5片段(vs_fish_a/b/c+fs_fish+fs_snowvol)空行占位剔除
            //     — bh6全部(内置t6+动态鱼缸)走鱼批宿主fs_mesh_fish(fishIdx
            //     全收), uber所有pass(mega残/opq/caster/超采样)排除bh6=
            //     鱼族在uber为死代码(实测mainBody零外部符号依赖);
            //     鱼片段(lua注入fs_fish_skin等)变化只重编宿主(~98KB)
            //     不再触发uber重编。动态bh5/12/16仍走mega残, 鸟/虫/烟/
            //     纸/雪片段uber必留不可剔。
            const bool isTypeInc =
                incFs.find(std::string(kParticleDirPrefix) + "type/") !=
                std::string::npos;
            if (isTypeInc) {
                const bool emitHost =
                    curRel.rfind(std::string(kParticleDirPrefix) + "cs_emit_", 0) == 0;
                bool meshHost = false, uberLive = false;
                if (!emitHost) {
                    for (auto& s : stack) {
                        if (s.find("vs_mesh_") != std::string::npos ||
                            s.find("fs_mesh_") != std::string::npos) {
                            meshHost = true;
                            break;   // 宿主链优先(宿主经uber展开, 恒全量)
                        }
                        if (s.find("vs_particle_mesh") != std::string::npos ||
                            s.find("fs_particle_mesh") != std::string::npos)
                            uberLive = true;
                    }
                }
                if (!emitHost && !meshHost &&
                    (curRel.find("vs_particle_mesh") != std::string::npos ||
                     curRel.find("fs_particle_mesh") != std::string::npos))
                    uberLive = true;   // curRel自身=uber(顶层编译)
                std::string base = inc;
                size_t sl = base.find_last_of('/');
                if (sl != std::string::npos) base = base.substr(sl + 1);
                // (#2597 B4②) 鱼族死片段剔除: uber链恒剔(与激活集无关,
                // gen空集场景同生效); 宿主链(vs_mesh_fish)恒全量不受影响
                bool drop = false;
                if (uberLive && !meshHost) {
                    static const char* const kUberDeadFish[] = {
                        "vs_fish_a.hlsl", "vs_fish_b.hlsl", "vs_fish_c.hlsl",
                        "fs_fish.hlsl", "fs_snowvol.hlsl"};
                    for (auto* d : kUberDeadFish)
                        if (base == d) { drop = true; break; }
                }
                // 激活集过滤(豁免链: A3 emit宿主/B2 mesh宿主/B4 uber链恒全量)
                if (!drop && activeTypes && !emitHost && !meshHost && !uberLive &&
                    !activeTypes->count(base))
                    drop = true;
                if (drop) {
                    out += '\n';
                    pos = next;
                    lineNo++;
                    continue;
                }
            }
            // 循环检测
            for (auto& s : stack) {
                if (s == incFs) {
                    LOGW("[shaderMgr] ERROR #include cycle: %s -> %s\n",
                             curRel.c_str(), inc.c_str());
                    return false;
                }
            }
            std::string incBody;
            uint64_t mt; int64_t sz;
            if (!statFile(incFs, mt, sz) || !readFileUtf8(incFs, incBody)) {
                LOGW("[shaderMgr] ERROR cannot read #include \"%s\" (from %s:%d)\n",
                         inc.c_str(), curRel.c_str(), lineNo);
                return false;
            }
            // 记录依赖 (去重) — 含原始字节哈希(#3133 内容复核判据)
            {
                const uint64_t ih = fnv1aBytes(incBody.data(), incBody.size());
                bool dup = false;
                for (auto& d : deps)
                    if (d.fsPath == incFs) { dup = true; d.mtime = mt; d.size = sz; d.hash = ih; break; }
                if (!dup) {
                    ShaderEntry::Dep d;
                    d.fsPath = incFs;
                    size_t rl = incFs.rfind(g_root + "/");
                    d.relPath = (rl == 0) ? incFs.substr(g_root.size() + 1) : incFs;
                    d.mtime = mt; d.size = sz; d.hash = ih;
                    deps.push_back(std::move(d));
                }
            }
            stack.push_back(incFs);
            std::string expanded;
            // 行号指令: include 内容从 1 计; 展开完恢复主文件行号 (下一行)
            bool ok = expandIncludes(incBody, inc, deps, stack, depth + 1,
                                     expanded, activeTypes);
            stack.pop_back();
            if (!ok) return false;
            out += "#line 1\n";
            out += expanded;
            if (!expanded.empty() && expanded.back() != '\n') out += '\n';
            out += "#line " + std::to_string(lineNo + 1) + "\n";
        } else {
            out += line;
            if (next <= src.size() && eol < src.size()) out += '\n';
        }
        pos = next;
        lineNo++;
    }
    return true;
}

// (重)加载 entry: 读主文件 → 展开 #include → 更新缓存。返回 false=读盘/展开失败
static bool reloadEntryLocked(ShaderEntry& e) {
    std::string content;
    uint64_t mt;
    int64_t sz;
    if (!statFile(e.fsPath, mt, sz) || !readFileUtf8(e.fsPath, content)) {
        std::string gs;
        for (auto& g : e.groups) gs += gs.empty() ? g : "," + g;
        LOGW("[shaderMgr] ERROR cannot read %s (groups=%s)\n",
                 e.fsPath.c_str(), gs.c_str());
        return false;
    }
    e.rawHash = fnv1aBytes(content.data(), content.size());   // 展开前的主文件原始字节哈希
    // 含 #include 才走展开路径 (纯文件零开销)
    if (content.find("#include") != std::string::npos) {
        std::vector<ShaderEntry::Dep> deps;
        std::vector<std::string> stack;
        std::string expanded;
        stack.push_back(e.fsPath);
        if (!expandIncludes(content, e.relPath, deps, stack, 0, expanded,
                            g_activeTypeFiles.empty() ? nullptr
                                                      : &g_activeTypeFiles))
            return false;
        e.deps = std::move(deps);
        e.content = std::move(expanded);
    } else {
        e.deps.clear();
        e.content = std::move(content);
    }
    e.mtime = mt;
    e.size = sz;
    e.loaded = true;
    e.activeTypeGenApplied = g_activeTypeGen;   // 本次展开所用的激活集
    g_contentGen++;   // 内容代数++ → 各 entry 注入拼接缓存失效重拼
    // last-good 服役 — engage 期间粒子源码以快照内容覆盖(mtime/size
    // 保持真实文件值 → 服役期 detectLocked 不误派发); disengage 时由
    // serveLastGood(false) 重读真实源码。仅 GL粒子域前缀(其余组走正常
    // 路径, DX11侧D3DCompile毫秒级无此需求)。快照存的是展开#include后的
    // e.content 同构内容, 直接服役语义一致。
    if (g_serveLastGood &&
        e.relPath.rfind(kParticleDirPrefix, 0) == 0) {
        std::string base = snapshotBaseDir();
        if (!base.empty()) {
            std::string snap;
            if (readFileUtf8Local(base + "/" + e.relPath, snap) && !snap.empty() &&
                snap != e.content) {
                e.content = std::move(snap);
                e.servedStale = true;
            }
        }
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------- public

void init() {
    std::lock_guard<std::mutex> lk(g_mutex);
    initLocked();
}

void setActiveTypeFiles(const std::set<std::string>& names) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (names == g_activeTypeFiles) return;
    g_activeTypeFiles = names;
    g_activeTypeGen++;
    LOGD("[shaderMgr] activeTypeFiles -> %u module(s), gen=%u\n",
             (unsigned)names.size(), g_activeTypeGen);
}

bool activeTypeFilesEmpty() {
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_activeTypeFiles.empty();
}

bool activeTypeFilesContains(const char* base) {
    if (!base || !*base) return false;
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_activeTypeFiles.count(base) > 0;
}

const char* getSource(const char* relPath, const char* group) {
    if (!relPath || !*relPath || !group || !*group) return nullptr;
    std::lock_guard<std::mutex> lk(g_mutex);
    initLocked();
    if (g_root.empty()) {
        LOGW("[shaderMgr] ERROR shader root not found for %s\n", relPath);
        return nullptr;
    }
    std::string key(relPath);
    normalizeSlashes(key);
    auto it = g_entries.find(key);
    if (it == g_entries.end()) {
        ShaderEntry e;
        e.relPath = key;
        e.fsPath = g_root + "/" + key;
        e.groups.insert(group);
        it = g_entries.emplace(key, std::move(e)).first;
    } else {
        it->second.groups.insert(group);   // #10138 追加消费组归属
    }
    ShaderEntry& e = it->second;
    if (!e.loaded || e.activeTypeGenApplied != g_activeTypeGen) {
        if (!reloadEntryLocked(e)) return nullptr;
    }
    // 应用 Lua 注入标记行替换 (无标记文件零开销 — 拼接缓存签名命中)
    applyInjectsLocked(e);
    return e.injected.empty() ? e.content.c_str() : e.injected.c_str();
}

void registerGroup(const char* name, RebuildFn fn, void* userdata) {
    if (!name || !fn) return;
    std::lock_guard<std::mutex> lk(g_mutex);
    GroupEntry g;
    g.name = name;
    g.fn = fn;
    g.userdata = userdata;
    g_groups[name] = g;
}

// 线程安全源码拷贝 — 与 getSource 同逻辑但锁内复制内容串。
// 后台编译线程用: getSource 返回的指针在并发热重载(std::move 重载 entry
// 内容)时悬挂, 拷贝后编译期间无生命周期问题。
bool getSourceCopy(const char* relPath, const char* group, std::string& out) {
    if (!relPath || !*relPath || !group || !*group) return false;
    std::lock_guard<std::mutex> lk(g_mutex);
    initLocked();
    if (g_root.empty()) {
        LOGW("[shaderMgr] ERROR shader root not found for %s\n", relPath);
        return false;
    }
    std::string key(relPath);
    normalizeSlashes(key);
    auto it = g_entries.find(key);
    if (it == g_entries.end()) {
        ShaderEntry e;
        e.relPath = key;
        e.fsPath = g_root + "/" + key;
        e.groups.insert(group);
        it = g_entries.emplace(key, std::move(e)).first;
    } else {
        it->second.groups.insert(group);   // #10138 追加消费组归属
    }
    ShaderEntry& e = it->second;
    if (!e.loaded || e.activeTypeGenApplied != g_activeTypeGen) {
        if (!reloadEntryLocked(e)) return false;
    }
    applyInjectsLocked(e);
    out = e.injected.empty() ? e.content : e.injected;
    return true;
}

// base 形态拷贝 — e.content 原样(不拼接注入), 供 base 程序
// 集预编译。调用点已知所属组; group 参数默认 particles(主调用方),
// 自动 sweep 等非粒子域调用传实际子域组名(避免热重载组污染)。
bool getSourceCopyBase(const char* relPath, std::string& out,
                       const char* group) {
    if (!relPath || !*relPath) return false;
    std::lock_guard<std::mutex> lk(g_mutex);
    initLocked();
    if (g_root.empty()) {
        LOGW("[shaderMgr] ERROR shader root not found for %s\n", relPath);
        return false;
    }
    std::string key(relPath);
    normalizeSlashes(key);
    auto it = g_entries.find(key);
    if (it == g_entries.end()) {
        ShaderEntry e;
        e.relPath = key;
        e.fsPath = g_root + "/" + key;
        e.groups.insert(group && *group ? group : "particles");
        it = g_entries.emplace(key, std::move(e)).first;
    }
    ShaderEntry& e = it->second;
    if (!e.loaded) {
        if (!reloadEntryLocked(e)) return false;
    }
    out = e.content;
    return true;
}

// (#11678) 全量展开共用核(g_mutex 持有) — 主文件直读 + 空激活集展开到
// 临时串。不触碰 entry 缓存(activeTypeGenApplied/e.content 不动), 当前
// 激活集的缓存展开不受影响; entry 存在时补登记消费组。
static bool expandFullLocked(const char* relPath, const char* group,
                             std::string& expanded) {
    std::string key(relPath);
    normalizeSlashes(key);
    auto it = g_entries.find(key);
    if (it == g_entries.end()) {
        ShaderEntry e;
        e.relPath = key;
        e.fsPath = g_root + "/" + key;
        if (group && *group) e.groups.insert(group);
        it = g_entries.emplace(key, std::move(e)).first;
    } else if (group && *group) {
        it->second.groups.insert(group);   // #10138 追加消费组归属
    }
    std::string content;
    uint64_t mt;
    int64_t sz;
    if (!statFile(it->second.fsPath, mt, sz) ||
        !readFileUtf8(it->second.fsPath, content)) {
        LOGW("[shaderMgr] ERROR cannot read %s (full expand)\n", relPath);
        return false;
    }
    if (content.find("#include") == std::string::npos) {
        expanded = std::move(content);
        return true;
    }
    std::vector<ShaderEntry::Dep> deps;   // 丢弃: 全量展开不做热重载登记
    std::vector<std::string> stack;
    stack.push_back(it->second.fsPath);
    return expandIncludes(content, it->second.relPath, deps, stack, 0, expanded,
                          /*activeTypes=*/nullptr);
}

bool getSourceCopyFull(const char* relPath, const char* group, std::string& out) {
    if (!relPath || !*relPath || !group || !*group) return false;
    std::lock_guard<std::mutex> lk(g_mutex);
    initLocked();
    if (g_root.empty()) {
        LOGW("[shaderMgr] ERROR shader root not found for %s\n", relPath);
        return false;
    }
    std::string expanded;
    if (!expandFullLocked(relPath, group, expanded)) return false;
    // 注入拼接与 getSourceCopy 同语义(含 base-first 抑制): 临时 entry
    // 走同一 applyInjectsLocked(只读全局注入态/写临时 injected, 诊断
    // 集合按 relPath 更新与正路一致)。不回写任何 entry 缓存。
    // 代数戳置~0u 强制失配 — 进程零代数(双0)时签名比对会误命中跳过拼接。
    ShaderEntry tmp;
    tmp.relPath = relPath;
    tmp.loaded = true;
    tmp.injectGenApplied = ~0u;
    tmp.contentGenApplied = ~0u;
    tmp.content = std::move(expanded);
    applyInjectsLocked(tmp);
    out = tmp.injected.empty() ? tmp.content : tmp.injected;
    return true;
}

bool getSourceCopyBaseFull(const char* relPath, std::string& out) {
    if (!relPath || !*relPath) return false;
    std::lock_guard<std::mutex> lk(g_mutex);
    initLocked();
    if (g_root.empty()) {
        LOGW("[shaderMgr] ERROR shader root not found for %s\n", relPath);
        return false;
    }
    std::string expanded;
    if (!expandFullLocked(relPath, nullptr, expanded)) return false;
    out = std::move(expanded);
    return true;
}

// ---- 共享检测 (g_mutex 持有) — stat比对/重读/标记dirty ----------
// pendingActivity: 存在待处理变化(本轮新检出 dirty 或遗留 dirty/injectDirty);
// fileActivity: 本轮检出了实际内容变化(新活动, 用于事件侧静默窗顺延)。
static bool detectLocked(bool* fileActivity) {
    if (fileActivity) *fileActivity = false;
    unsigned fpkGen = fpk::generation();
    if (fpkGen != g_fpkGenSeen) {
        g_fpkGenSeen = fpkGen;
        for (auto& kv : g_entries) kv.second.mtime = 0;
    }
    // (#3133) 内容寻址复核 — mtime/size 相同但字节内容变(等长替换、工具保持
    // mtime、git 等长回退)时旧判据漏检: entry 不重载 → 编译键不变 → 磁盘
    // 缓存命中旧 DXBC = 画面停在旧产物。每 2s 一轮重读已加载源文件与 include
    // 依赖的原始字节比对哈希(watcher 线程, 非渲染线程)。
    const double nowT = nowSec();
    const bool verifyDue = (nowT - g_contentVerifyAt) >= 2.0;
    if (verifyDue) g_contentVerifyAt = nowT;
    bool anyDirty = false;
    for (auto& kv : g_entries) {
        ShaderEntry& e = kv.second;
        uint64_t mt;
        int64_t sz;
        if (!statFile(e.fsPath, mt, sz)) continue;   // 暂时不可读: 不处理
        bool changed = (mt != e.mtime || sz != e.size);
        // #include 依赖检测: 任一 common 文件变化 → 重新展开
        if (!changed) {
            for (auto& d : e.deps) {
                uint64_t dmt; int64_t dsz;
                if (statFile(d.fsPath, dmt, dsz) && (dmt != d.mtime || dsz != d.size)) {
                    changed = true;
                    break;
                }
            }
        }
        // 哈希复核(mtime/size 未变才做): 主文件原始字节或任一依赖字节变 → 重载
        if (!changed && verifyDue && e.loaded) {
            std::string raw;
            if (readFileUtf8(e.fsPath, raw) &&
                fnv1aBytes(raw.data(), raw.size()) != e.rawHash) {
                changed = true;
            } else {
                for (auto& d : e.deps) {
                    std::string draw;
                    if (readFileUtf8(d.fsPath, draw) &&
                        fnv1aBytes(draw.data(), draw.size()) != d.hash) {
                        changed = true;
                        break;
                    }
                }
            }
        }
        if (changed) {
            std::string old = std::move(e.content);
            e.content.clear();
            if (!reloadEntryLocked(e)) {
                e.content = std::move(old);   // 重载失败: 保留旧内容(重建用旧shader)
                e.loaded = true;
                continue;
            }
            if (e.content != old) {
                e.dirty = true;
                e.contentChanged = true;      // 事件侧文件名收集
                anyDirty = true;
                if (fileActivity) *fileActivity = true;
                std::string gs;
                for (auto& g : e.groups) gs += gs.empty() ? g : "," + g;
                LOGI("[shaderMgr] RELOAD %s (groups=%s)\n",
                         e.relPath.c_str(), gs.c_str());
            }
            // 内容相同(touch-only/include无实质变化): mtime/size 已在 reload 更新
        }
    }
    if (!anyDirty) {
        // Lua 注入变化 (独立于文件 mtime) — 含变更 hook 标记行的
        // entries 视为 dirty, 与文件热重载同管线收组重建
        for (auto& kv : g_entries) {
            if (kv.second.dirty || kv.second.injectDirty) { anyDirty = true; break; }
        }
    }
    return anyDirty;
}

// ---- 共享收集 (g_mutex 持有) — dirty/injectDirty→组去重+变化文件名 ----
static void collectLocked(std::vector<GroupEntry>& toRebuild,
                          std::vector<std::string>* changedFiles) {
    bool anyInjectDirty = false;
    for (auto& kv : g_entries) {
        ShaderEntry& e = kv.second;
        if (!e.dirty && !e.injectDirty && !e.contentChanged) continue;
        if (e.dirty) {
            e.dirty = false;
            // #10138: 多组归属 — 文件被多组消费时全部收集(共享vs_full/
            // vs_top_left 等); 去重后压入
            for (auto& gn : e.groups) {
                auto git = g_groups.find(gn);
                if (git == g_groups.end()) continue;
                bool dup = false;
                for (auto& t : toRebuild)
                    if (t.name == git->second.name) { dup = true; break; }
                if (!dup) toRebuild.push_back(git->second);
            }
        }
        // 内容变化文件名 (contentChanged 在此消费清除; legacy调用传
        // nullptr 不收集但同样清除 — 单一驱动方, 不残留)
        if (e.contentChanged) {
            e.contentChanged = false;
            if (changedFiles) changedFiles->push_back(e.relPath);
        }
        if (e.injectDirty) anyInjectDirty = true;
    }
    // injectDirty 延迟消费 — 此处不清除,
    // 由组重建回调在 reloadPrograms 实际执行后 clearInjectDirtyIfUnchanged()
    // 清除。"先清 dirty 再回调"在回调早退(pwMode !s_pwReady 等未就绪
    // 窗口)时会静默吞掉注入, 且内容相同的重复提交不置 dirty → 无自愈。
    // 保留 dirty → 未就绪时下轮重试直到回调真正执行。
    if (anyInjectDirty) {
        bool hasParticles = false;
        for (auto& t : toRebuild)
            if (t.name == "particles") { hasParticles = true; break; }
        if (!hasParticles) {
            auto git = g_groups.find("particles");
            if (git != g_groups.end()) toRebuild.push_back(git->second);
        }
        g_inflightInjectGen = g_injectGen;   // 对账基准(投递时的代数)
    }
}

// 重标脏 — 组内全部已加载entry置dirty。派发被放弃路径(启动静默期
// 跳过/在飞跳过)的补偿: collectLocked已清dirty, 直接放弃会丢失本次文件
// 重载; 重标后下轮pollEvents重新收集派发, 签名比对保证内容未变时重建
// 零成本。返回标记的entry数(0=组不存在/无已加载entry)。
int markGroupDirty(const char* group) {
    if (!group || !*group) return 0;
    std::lock_guard<std::mutex> lk(g_mutex);
    int n = 0;
    for (auto& kv : g_entries) {
        if (kv.second.groups.count(group) && kv.second.loaded) {
            kv.second.dirty = true;
            n++;
        }
    }
    return n;
}

std::string rootDir() {
    std::lock_guard<std::mutex> lk(g_mutex);
    initLocked();
    return g_root;
}

// 组内已加载源文件清单 — 数据驱动热重载(#2421): 使用即登记(getSource/
// getSourceCopy), 登记即跟踪。g_entries为map → 返回序=字典序(确定性,
// 签名/任务序稳定)。
std::vector<std::string> groupSourcePaths(const char* group) {
    std::vector<std::string> out;
    if (!group || !*group) return out;
    std::lock_guard<std::mutex> lk(g_mutex);
    for (auto& kv : g_entries)
        if (kv.second.loaded && kv.second.groups.count(group))
            out.push_back(kv.first);
    return out;
}

// relPath列表标脏 — 匹配entry本体或include依赖
// (依赖文件通常非entry本体, 单匹配entry会漏掉"改common头文件"场景)。
int markPathsDirty(const std::vector<std::string>& relPaths) {
    if (relPaths.empty()) return 0;
    std::lock_guard<std::mutex> lk(g_mutex);
    initLocked();
    if (g_root.empty()) return 0;
    // relPath → fsPath 集合 (与 entry/deps 存储形态一致: g_root前缀正斜杠)
    std::set<std::string> want;
    for (auto& rel : relPaths) {
        std::string key(rel);
        normalizeSlashes(key);
        want.insert(g_root + "/" + key);
    }
    int n = 0;
    for (auto& kv : g_entries) {
        ShaderEntry& e = kv.second;
        if (!e.loaded) continue;
        bool hit = want.count(e.fsPath) > 0;
        if (!hit) {
            for (auto& d : e.deps) {
                if (want.count(d.fsPath)) { hit = true; break; }
            }
        }
        if (hit) {
            e.dirty = true;
            n++;
        }
    }
    return n;
}

void pollHotReload() {
    // 节流: 500ms 检测一次
    double now = nowSec();
    if (now - g_lastPollTime < 0.5) return;
    g_lastPollTime = now;

    std::vector<GroupEntry> toRebuild;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (!detectLocked(nullptr)) return;
        collectLocked(toRebuild, nullptr);
        if (toRebuild.empty()) return;
        g_version.fetch_add(1);
        g_reloadCount++;
    }
    // 互斥锁外回调 (rebuild 内部会重新 getSource)
    for (auto& g : toRebuild) {
        LOGD("[shaderMgr] rebuild group '%s'\n", g.name.c_str());
        g.fn(g.userdata);
    }
}

// 资源热重载中心事件轮询 — 去抖(0.5s静默)+冷却(10s)。
// watcher线程调用; 组重建由调用方后台执行(本函数不执行任何 rebuild)。
int pollEvents(std::vector<std::string>& changedRelPaths,
               std::vector<std::string>& outGroups) {
    double now = nowSec();
    if (now - g_evtLastPoll < 0.15) return 0;   // 独立节流 150ms
    g_evtLastPoll = now;
    std::vector<GroupEntry> toRebuild;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        unsigned genBefore = g_injectGen;
        bool fileActivity = false;
        bool pending = detectLocked(&fileActivity);
        if (!pending) return 0;
        // 新活动(文件内容变化或注入代数前进) → 静默窗顺延 (编辑器多次写盘/
        // 逐hook提交合并为一次重建)
        bool newActivity = fileActivity || (g_injectGen != g_evtLastInjectGen);
        if (newActivity) {
            g_evtQuietUntil = now + 0.25;   // 静默窗 0.25s(2s热重载链路)
            g_evtLastInjectGen = g_injectGen;
        }
        if (now < g_evtQuietUntil) return 0;    // 静默期内: 等写盘稳定
        if (now < g_evtCooldownUntil) return 0; // 冷却期: dirty保留, 到期补跑
        collectLocked(toRebuild, &changedRelPaths);
        if (toRebuild.empty()) return 0;
        for (auto& t : toRebuild) outGroups.push_back(t.name);
        g_version.fetch_add(1);
        g_reloadCount++;
        g_evtCooldownUntil = now + 1.2;        // 冷却1.2s(2s链路)
    }
    return 1;
}

// 强制版 pollEvents (Ctrl+L强制扫描) — 立即检出+绕过静默窗/
// 冷却收集派发。触发后同样进入冷却(防自动轮询紧跟重复重建)。
int forcePoll(std::vector<std::string>& changedRelPaths,
              std::vector<std::string>& outGroups) {
    double now = nowSec();
    std::vector<GroupEntry> toRebuild;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        bool fileActivity = false;
        detectLocked(&fileActivity);   // 立即检出最新盘上变化(含include依赖)
        collectLocked(toRebuild, &changedRelPaths);
        if (toRebuild.empty()) return 0;
        for (auto& t : toRebuild) outGroups.push_back(t.name);
        g_version.fetch_add(1);
        g_reloadCount++;
        g_evtCooldownUntil = now + 1.2;   // 与pollEvents同冷却语义
    }
    return 1;
}

// (#2613) 注入活动静止判据 — 是否存在未派发消费的 injectDirty。
// watcher 在派发前查此标志 + luaBusy: lua worker 正忙(脚本批量执行中,
// set_inject 还会来) → 派发顺延, 等空闲以稳定注入集重建, 防半注册
// 中间态源进编译管线(键漂移=首跑现场冷编译根因)。任意线程。
bool hasPendingInjectActivity() {
    std::lock_guard<std::mutex> lk(g_mutex);
    for (auto& kv : g_entries)
        if (kv.second.loaded && kv.second.injectDirty) return true;
    return false;
}

// (#2613) 距最近一次注入活动的毫秒数 — watcher 派发前判静止(默认阈值
// 800ms: 合并逐 hook 注入序列为一次终态重建; 长间隔序列各自独立生效)。
double injectQuietForMs() {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_lastInjectActivity <= 0.0) return 1e12;   // 从无活动=恒静止
    double d = (nowSec() - g_lastInjectActivity) * 1000.0;
    return d > 0.0 ? d : 0.0;
}

// 注入延迟消费的对账清除 — 仅当自投递以来无新注入提交(代数未前进)时
// 才清 injectDirty; 有新提交则保留 dirty 由下轮带最新内容重编, 零丢失。
// #2077: 编译失败路径必须传 keepDirty=true — dirty被清+setLuaInject幂等
// 去重拦同内容重提交 = 失败的注入在本进程内永不重试(旧程序永久服役,
// tetris平面方块悬案根因)。保留dirty走watcher冷却节奏自动重编。
void clearInjectDirtyIfUnchanged(unsigned gen, bool keepDirty) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (gen != g_inflightInjectGen) return;   // 期间有新提交: 保留重试
    if (!keepDirty) {
        for (auto& kv : g_entries) kv.second.injectDirty = false;
        // #9628: 本轮投递代数及之前的 owner 待编译记录 → 编译完成
        // (设置页扩展行"正在编译着色器..."→"已启用")。
        for (auto it = g_ownerPendingGen.begin();
             it != g_ownerPendingGen.end();) {
            if (it->second <= gen) it = g_ownerPendingGen.erase(it);
            else ++it;
        }
    }
    g_inflightInjectGen = 0;
}

void setInjectOwnerCaller(const char* owner, const char* caller) {
    if (!owner || !*owner || !caller || !*caller) return;
    std::lock_guard<std::mutex> lk(g_mutex);
    g_ownerCaller[owner] = caller;
}

// (#2547) 无对账全清 injectDirty — particles组启动静默期跳过派发专用:
// injectDirty 持留会驱动 watcher 冷却节奏反复派发再跳过(视频模式/慢init
// 首帧迟迟未就绪时无限循环刷日志)。清除后由首帧就绪事件
// (setOwnerFirstFrameDone→markGroupDirty) 重派, 组重建的sig比对保证内容
// 语义不丢: 源码/注入真实变化→sig变→真重建; 未变→零成本skip。
// ownerPendingGen 一并清(扩展行"编译中"状态随重派收敛)。
void clearInjectDirtyAll() {
    std::lock_guard<std::mutex> lk(g_mutex);
    for (auto& kv : g_entries) kv.second.injectDirty = false;
    g_ownerPendingGen.clear();
    g_inflightInjectGen = 0;
}

unsigned injectGen() {
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_injectGen;
}

// 已注册注入 hook 对应的磁盘载体文件相对路径(#2103: 热重载"shader注入"
// 提示要显示实际文件)。注入代码经 @LUA_INJECT:hook 标记行拼接进粒子 shader,
// 磁盘载体 = <root>/<域>/particle/inject/<hook><域扩展名>。返回正斜杠相对
// 路径, 文件名(去扩展)字典序。无注册 hook 返回空。
std::vector<std::string> getInjectFiles() {
    std::lock_guard<std::mutex> lk(g_mutex);
    std::vector<std::string> out;
    for (auto& kv : g_injects) {
        if (kv.second.empty()) continue;   // 清除后遗留空槽不计
        bool safe = !kv.first.empty();
        for (char c : kv.first)
            if (!(isalnum((unsigned char)c) || c == '_')) { safe = false; break; }
        if (!safe) continue;
        out.push_back(std::string(kParticleDirPrefix) + "inject/" + kv.first +
                      kInjectExt);
    }
    std::sort(out.begin(), out.end());
    return out;
}

unsigned version() { return g_version.load(); }
int reloadCount() { return g_reloadCount; }

// ---------------------------------------------------------------- 注入 API
// owner参数 — 同一hook多脚本并存(各属主独立槽位按id序拼接;
// 各注入体自身按type守卫作用域)。缺省""=legacy单槽。

// #9628: owner 任一已注册 hook 的标记行是否落在已加载 entry(有消费者)。
// 单提交(setLuaInject)与批量收口(endInjectBatch)共用。无消费者的 owner
// 不得置"待编译"pending: 无 injectDirty = 无派发, 对账清除
// (clearInjectDirtyIfUnchanged)永不发生, 设置页扩展行会永久停在
// "正在编译着色器..."。须持有 g_mutex。
static bool ownerHasLoadedConsumerLocked(const std::string& own) {
    for (auto& kv : g_injects) {
        if (kv.second.find(own) == kv.second.end()) continue;
        std::string tag = std::string(kInjectTag) + kv.first;
        for (auto& kv2 : g_entries) {
            if (!kv2.second.loaded) continue;
            if (kv2.second.content.find(tag) != std::string::npos)
                return true;
        }
    }
    return false;
}

unsigned setLuaInject(const char* hook, const char* code, const char* owner) {
    if (!hook || !*hook) return g_injectGen;
    std::lock_guard<std::mutex> lk(g_mutex);
    initLocked();
    std::string key(hook);
    std::string val(code ? code : "");
    std::string own(owner ? owner : "");
    bool changed;
    auto it = g_injects.find(key);
    if (val.empty()) {
        // 清除该 owner 槽位; 全空则整 hook 撤销
        if (it != g_injects.end()) {
            auto oit = it->second.find(own);
            changed = (oit != it->second.end());
            if (changed) it->second.erase(oit);
            if (it->second.empty()) {
                g_injects.erase(it);
                g_markerMatched.erase(key);  // 诊断集同步(撤销接线)
            }
        } else {
            changed = false;
        }
    } else {
        if (it == g_injects.end()) {
            changed = true;
            g_injects[key][own] = val;
        } else {
            auto oit = it->second.find(own);
            changed = (oit == it->second.end()) || (oit->second != val);
            if (changed) it->second[own] = val;
        }
    }
    if (!changed) return g_injectGen;
    g_lastInjectActivity = nowSec();   // (#2613) 注入活动计时(静止判据)
    if (g_injectBatch > 0) {
        // (#2613) 批量屏障期: 只写表+接线诊断集, 不推进代数不标dirty —
        // 拼接签名(g_injectGen)冻结=装载进入时状态, 编译管线不见半注册
        // 中间态(键漂移=首跑现场冷编译根因); endInjectBatch 统一收口。
        g_injectBatchDirty = true;
        g_injectBatchOwners.insert(own);
        LOGD("[shaderMgr] LUA_INJECT '%s'[%s] %s (batched, gen=%u)\n",
                 key.c_str(), own.c_str(), val.empty() ? "cleared" : "updated",
                 g_injectGen);
        return g_injectGen;
    }
    g_injectGen++;
    // 标记含该 hook 标记行的已加载 entries → 下轮 pollHotReload (≤500ms)
    // 收组回调 rebuild → 重新 getSource (拼接新代码) → 内容寻址自动重编
    std::string tag = std::string(kInjectTag) + key;
    int marked = 0;
    for (auto& kv : g_entries) {
        ShaderEntry& e = kv.second;
        if (!e.loaded) continue;
        if (e.content.find(tag) != std::string::npos) {
            e.injectDirty = true;
            marked++;
        }
    }
    // #9628: owner"待编译"状态只在提交真正排入编译管线时记录 —
    // 本次hook或该owner任一已注册hook的标记行落在已加载entry(有消费者),
    // 对账清除见 clearInjectDirtyIfUnchanged。全部无已加载消费者(宿主
    // 文件未加载/激活集未含, 如启动无图时lua boot提交)时注入将在下次
    // 源码装配时自然拼入, 无管线工作 → 不置"编译中"(否则设置页扩展行
    // 永久停在"正在编译着色器...": 无派发=对账清除永不发生)。
    if (marked <= 0 && ownerHasLoadedConsumerLocked(own)) marked = 1;
    if (marked > 0)
        g_ownerPendingGen[own] = g_injectGen;
    else
        g_ownerPendingGen.erase(own);
    LOGD("[shaderMgr] LUA_INJECT '%s'[%s] %s (gen=%u)\n", key.c_str(),
             own.c_str(), val.empty() ? "cleared" : "updated", g_injectGen);
    return g_injectGen;
}

// base-first: 抑制期注入按无注入拼接 — 基础版程序源指纹恒定
// (不随lua注入内容漂移), 驱动GLCache恒热, 启动期initParticleUI免付
// lua改动后的注入冷编译(5~10s/程序); init完成后解除+forceInjectRebuild
// 由热重载后台线程补编译注入版adopt换装。状态切换自增注入代数
// (applyInjectsLocked签名失效 → 下次getSource重新拼接)。
void setInjectSuppressed(bool suppressed) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_injectSuppressed.load(std::memory_order_relaxed) == suppressed)
        return;
    g_injectSuppressed.store(suppressed, std::memory_order_relaxed);
    if (g_injectBatch > 0) {
        // (#2613) 屏障期状态照记但代数推进延后 — endInjectBatch 统一失效
        // 拼接缓存(屏障期拼接走 g_injectsFrozen, 状态切换即时生效)。
        g_injectBatchDirty = true;
        LOGD("[shaderMgr] inject %s (batched, gen=%u)\n",
                 suppressed ? "SUPPRESSED(base-first)" : "restored", g_injectGen);
        return;
    }
    g_injectGen++;
    LOGD("[shaderMgr] inject %s (gen=%u)\n",
             suppressed ? "SUPPRESSED(base-first)" : "restored", g_injectGen);
}

// (#2613) 装载期注入批量屏障 — 见文件头 g_injectBatch 声明处设计注释。
// begin/end 必须配对(可嵌套); end 收口动作与 forceInjectRebuild 同语义
// (代数+1+全部含标记行 entries 标 dirty), watcher 下轮收组直接以全部
// hook 就绪的终态重建 = gen inject_full 预编译键, 磁盘 HIT 零现场编译。
int beginInjectBatch() {
    std::lock_guard<std::mutex> lk(g_mutex);
    int v = ++g_injectBatch;
    if (v == 1) {   // 最外层: 冻结进入时注入快照 + 清批状态
        g_injectsFrozen = g_injects;
        g_injectBatchDirty = false;
        g_injectBatchOwners.clear();
    }
    LOGD("[shaderMgr] inject batch begin (depth=%d, gen=%u)\n", v,
             g_injectGen);
    return g_injectGen;
}

void endInjectBatch() {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_injectBatch <= 0) return;
    if (--g_injectBatch > 0) return;   // 嵌套: 最外层统一收口
    unsigned prevGen = g_injectGen;
    g_injectsFrozen.clear();
    if (!g_injectBatchDirty) {
        g_injectBatchOwners.clear();
        LOGD("[shaderMgr] inject batch end (no-op, gen=%u)\n", prevGen);
        return;
    }
    // 与 forceInjectRebuild 等价的一次性收口: 代数+1 + 全部含标记行
    // entries 标 dirty(终态重建); batch 期间提交的 owner 置 pending
    // (#9628 对账链路: 重编译成功后 clearInjectDirtyIfUnchanged 清除)。
    g_injectGen++;
    g_lastInjectActivity = nowSec();   // (#2613) 静止窗口从收口起算
    int n = 0;
    for (auto& kv : g_entries) {
        ShaderEntry& e = kv.second;
        if (!e.loaded) continue;
        if (e.content.find(kInjectTag) != std::string::npos) {
            e.injectDirty = true;
            n++;
        }
    }
    for (auto& o : g_injectBatchOwners) {
        // #9628 同款消费者检查(修复: 收口曾无条件置 pending — 无消费者
        // 的 owner(如刚添加的鱼类粒子扩展, 宿主按需加载未 loaded)无
        // injectDirty=无派发, g_inflightInjectGen 恒 0, 对账清除条件
        // gen==inflight 永不成立 → 扩展行永久停在"正在编译着色器...")。
        if (ownerHasLoadedConsumerLocked(o))
            g_ownerPendingGen[o] = g_injectGen;
        else
            g_ownerPendingGen.erase(o);   // 无消费者: 不排管线, 旧pending自愈
    }
    g_injectBatchOwners.clear();
    LOGD("[shaderMgr] inject batch end: %d entries injectDirty (gen=%u→%u)\n",
             n, prevGen, g_injectGen);
}

// 强制注入版重建 — 含注入标记行的entry全部标injectDirty+代数+1,
// 下一轮watcher pollEvents收集派发particles组后台编译(suppressed→false
// 切换后调用; 未注册任何hook时零动作=基础版即当前版)。
void forceInjectRebuild() {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_injects.empty()) return;
    if (g_injectBatch > 0) {
        // (#2613) 屏障期退化为置批dirty — 收口统一推进(避免无效代数抖动;
        // 屏障期拼接走冻结快照, 此处推进无终态意义)。
        g_injectBatchDirty = true;
        return;
    }
    g_injectGen++;
    int n = 0;
    for (auto& kv : g_entries) {
        ShaderEntry& e = kv.second;
        if (!e.loaded) continue;
        if (e.content.find(kInjectTag) != std::string::npos) {
            e.injectDirty = true;
            n++;
        }
    }
    LOGD("[shaderMgr] forceInjectRebuild: %d entries injectDirty (gen=%u)\n",
             n, g_injectGen);
}

const char* getLuaInjectsJson() {
    std::lock_guard<std::mutex> lk(g_mutex);
    // 每次调用重建(不缓存) — inflightGen字段必须实时:
    // 派发置位g_inflightInjectGen发生在最后一次gen推进之后, 缓存会把该
    // 字段冻在0 → 扩展出生门永远看不到"编译在飞"→4s兜底放行→冷编译
    // 窗口出生base版同尺寸小鱼。JSON仅~5 hook条目, 调用频率
    // ≤数Hz(诊断RPC+扩展出生门轮询), 重建成本可忽略。
    {
        std::string out = "{";
        bool first = true;
        for (const auto& kv : g_injects) {
            if (!first) out += ",";
            first = false;
            // hook 名仅允许 [A-Za-z0-9_] (避免 JSON 转义问题)
            bool safe = !kv.first.empty();
            for (char c : kv.first)
                if (!(isalnum((unsigned char)c) || c == '_')) safe = false;
            if (!safe) continue;
            // {"hook": {"size": 总长, "owners": {"id": 长度}}}
            size_t total = 0;
            for (const auto& ov : kv.second) total += ov.second.size();
            out += "\"" + kv.first + "\":{\"size\":" + std::to_string(total)
                 + ",\"owners\":{";
            bool of = true;
            for (const auto& ov : kv.second) {
                bool osafe = true;
                for (char c : ov.first)
                    if (!(isalnum((unsigned char)c) || c == '_')) { osafe = false; break; }
                if (!osafe) continue;
                if (!of) out += ",";
                of = false;
                out += "\"" + ov.first + "\":" + std::to_string(ov.second.size());
            }
            out += "}}";
        }
        out += ",\"gen\":" + std::to_string(g_injectGen);
        // #9628: owner维度编译状态 — pending={owner:待编译代数}(空=全部
        // 编译完成), callers={owner:提交脚本路径}(设置页扩展行归属+诊断)。
        out += ",\"pending\":{";
        {
            bool pf = true;
            for (const auto& op : g_ownerPendingGen) {
                if (!pf) out += ",";
                pf = false;
                out += "\"" + op.first + "\":" + std::to_string(op.second);
            }
        }
        out += "},\"callers\":{";
        {
            bool cf = true;
            for (const auto& oc : g_ownerCaller) {
                bool csafe = !oc.first.empty() && !oc.second.empty();
                for (char c : oc.first)
                    if (!(isalnum((unsigned char)c) || c == '_')) { csafe = false; break; }
                if (!csafe) continue;
                std::string esc;
                for (char c : oc.second) {
                    if (c == '\\' || c == '"') esc.push_back('\\');
                    esc.push_back(c);
                }
                if (!cf) out += ",";
                cf = false;
                out += "\"" + oc.first + "\":\"" + esc + "\"";
            }
        }
        out += "}";
        // 暴露注入重建在飞状态 —
        // 非0=已投递待编译换装(reloadPrograms执行后clearInjectDirtyIfUnchanged
        // 对账清0); 扩展出生门据此延到注入版编译+adopt完成后才放行出生
        // (体型分化在lua注入GLSL, base版渲染=同尺寸原始模型小鱼)。
        // 只读诊断追加字段, 无消费者时零影响。
        out += ",\"inflightGen\":" + std::to_string(g_inflightInjectGen);
        // 诊断 — 已由真标记行接线的 hook 列表(空=标记行缺失/写错名 →
        // 注入代码永远不会被执行! 这是"注册成功但无任何效果"的静默失败唯一线索)
        out += ",\"matched\":[";
        bool mf = true;
        for (const auto& h : g_markerMatched) {
            if (g_injects.find(h) == g_injects.end()) continue;
            bool safe = !h.empty();
            for (char c : h)
                if (!(isalnum((unsigned char)c) || c == '_')) safe = false;
            if (!safe) continue;
            if (!mf) out += ",";
            mf = false;
            out += "\"" + h + "\"";
        }
        out += "]}";
        g_injectsJson = std::move(out);
    }
    return g_injectsJson.c_str();   // 有效期: 到下次调用 (调用方应立即拷贝)
}

int loadInjectSnippets() {
#ifdef _WIN32
    // 根目录 + inject 子目录 (持锁仅取 root, 避免与 setLuaInject 内部锁死锁)
    std::string root;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        initLocked();
        root = g_root;
    }
    if (root.empty()) return -1;
    std::string dirUtf8 = root + "/" + kParticleDirPrefix + "inject";
    // UTF-8 → UTF-16 (root 可能含非 ASCII 路径)
    int wlen = MultiByteToWideChar(CP_UTF8, 0, dirUtf8.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return 0;
    std::wstring dirW(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, dirUtf8.c_str(), -1, dirW.data(), wlen);
    if (!dirW.empty() && dirW.back() == L'\0') dirW.pop_back();

    // 收集 (stem, 内容) — 文件名(去扩展名)=hook名, 内容原样字节。
    // (#11678考古裁定) 只扫顶层: 子目录(inject/fish/*)是fishtank等扩展的
    // **模板**而非提交内容 — 扩展运行期以lua数据bake(declTable物种表+
    // __TT__/__TB__等占位符替换)后经set_inject(owner=fish)提交, 引擎侧
    // 无法复现bake结果(依赖运行期registry type id/物种表), 预应用原文
    // =编译无消费者的键(VM纯编译路径多付5个大shader ~分钟级)。baked
    // 注入的预编由插件装载链覆盖: gen setup与运行期同序装载插件 →
    // 扩展提交baked注入 → 收敛泵/无GPU分支的precompileInjectedSet按
    // 当时注入态编译 = 与运行期同键。
    struct Snip { std::string hook, code; };
    std::vector<Snip> snips;
    const wchar_t* kExtW = L".hlsl";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dirW + L"\\*" + kExtW).c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            // 文件名 → UTF-8 hook 名 (去扩展名)
            int n = WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1,
                                        nullptr, 0, nullptr, nullptr);
            if (n <= 0) continue;
            std::string nameUtf8(n - 1, 0);
            WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, nameUtf8.data(),
                                n, nullptr, nullptr);
            size_t dot = nameUtf8.rfind('.');
            if (dot == std::string::npos || dot == 0) continue;
            std::string hook = nameUtf8.substr(0, dot);
            // hook 名合法性同 getLuaInjectsJson: [A-Za-z0-9_] (源标记行同规则)
            bool safe = !hook.empty();
            for (char c : hook)
                if (!(isalnum((unsigned char)c) || c == '_')) { safe = false; break; }
            if (!safe) {
                LOGD("[shaderMgr] loadInjectSnippets: skip non-hook filename '%s'\n",
                         nameUtf8.c_str());
                continue;
            }
            std::string content;
            if (!readFileUtf8Local(dirUtf8 + "/" + nameUtf8, content) || content.empty()) {
                LOGW("[shaderMgr] loadInjectSnippets: cannot read/empty '%s'\n",
                         nameUtf8.c_str());
                continue;
            }
            snips.push_back({std::move(hook), std::move(content)});
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    {
        std::vector<fpk::DirEnt> extra;
        fpk::listDir(dirUtf8, extra);
        for (auto& d : extra) {
            if (d.isDir) continue;
            size_t dot = d.name.rfind('.');
            if (dot == std::string::npos || dot == 0) continue;
            std::string ext = d.name.substr(dot);
            for (char& c : ext)
                c = (char)tolower((unsigned char)c);
            if (ext != kInjectExt) continue;
            std::string hook = d.name.substr(0, dot);
            bool dup = false;
            for (auto& s : snips)
                if (s.hook == hook) { dup = true; break; }
            if (dup) continue;
            bool safe = !hook.empty();
            for (char c : hook)
                if (!(isalnum((unsigned char)c) || c == '_')) { safe = false; break; }
            if (!safe) continue;
            std::string content;
            if (!readFileUtf8Local(dirUtf8 + "/" + d.name, content) || content.empty()) continue;
            snips.push_back({std::move(hook), std::move(content)});
        }
    }
    // 锁外逐个注册 (setLuaInject 自带互斥)
    // owner="papers" — 通用顶层snippet自动注册(#2549: papers三段注入已
    // 原生内联宿主shader, 当前仓库顶层无snippet → 此处空扫返回0, 机制
    // 保留供后续静态注入片段使用)。
    // (#2613) 批量屏障包裹 — 逐个注册视为一个批, 收口统一终态重建。
    int n = 0;
    beginInjectBatch();
    for (auto& s : snips) {
        setLuaInject(s.hook.c_str(), s.code.c_str(), "papers");
        n++;
    }
    endInjectBatch();
    return n;
#else
    return 0;
#endif
}

// ---------------------------------------------------------------- last-good
int snapshotLastGood() {
    std::string base = snapshotBaseDir();
    if (base.empty()) return 0;
    // 锁内拷贝候选集: 已加载的 GL粒子域 entry 原始内容(含include展开)。
    // servedStale 跳过 — 快照服役中说明快照已是该内容, 写入=无效推进;
    // 真正的推进点 = disengage 后的真实内容经历一次成功 base init。
    std::vector<std::pair<std::string, std::string>> files;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        initLocked();
        for (auto& kv : g_entries) {
            ShaderEntry& e = kv.second;
            if (!e.loaded || e.servedStale) continue;
            if (e.relPath.rfind(kParticleDirPrefix, 0) != 0) continue;
            files.emplace_back(e.relPath, e.content);
        }
    }
    if (files.empty()) return 0;
    // 零写入快速路径: 现存快照与候选集完全一致(文件数+逐文件内容) → 直接
    // 返回, 常规启动/无变化adopt不产生任何IO(主+FS双系统各调一次也只有
    // 首次真正写盘)。
    {
        bool identical = true;
        for (auto& f : files) {
            std::string cur;
            if (!readFileUtf8Local(base + "/" + f.first, cur) || cur != f.second) {
                identical = false;
                break;
            }
        }
        if (identical) return 0;
    }
    // 整集原子写: tmp目录写全量 → 删旧 → 换名(防混合集被下次启动服役)。
    // tmp带pid后缀(#2217): 同目录多实例并发snapshot互不踩tmp(rename目标
    // 同名原子替换语义不变, 落败方读到对端整集=同一份真源, 无害)。
    char pidTag[24];
    snprintf(pidTag, sizeof(pidTag), "_%lu", GetCurrentProcessId());
    std::string tmp = base + "_tmp" + pidTag;
    std::string parent = base.substr(0, base.find_last_of('/'));
    removeDirRecursive(tmp);
    if (!ensureDirRecursive(parent) || !ensureDirRecursive(tmp)) {
        LOGW("[shaderMgr] #1960 snapshotLastGood: cannot create tmp dir\n");
        removeDirRecursive(tmp);
        return 0;
    }
    int written = 0;
    for (auto& f : files) {
        size_t slash = f.first.find_last_of('/');
        if (slash != std::string::npos) {
            std::string sub = tmp + "/" + f.first.substr(0, slash);
            if (!ensureDirRecursive(sub)) continue;
        }
        if (writeFileUtf8(tmp + "/" + f.first, f.second)) written++;
    }
    if (written != (int)files.size()) {
        LOGW("[shaderMgr] #1960 snapshotLastGood: wrote %d/%zu, keep old snapshot\n",
                 written, files.size());
        removeDirRecursive(tmp);
        return 0;
    }
    removeDirRecursive(base);
#ifdef _WIN32
    {
        std::wstring wBase, wTmp;
        // 本文件局部 utf8ToWide 返回错误串, 空=转换成功; 两路径都转换成功
        // 才原子改名(整集换入, 防混合集)。
        if (utf8ToWide(base, wBase).empty() && utf8ToWide(tmp, wTmp).empty()) {
            if (!MoveFileW(wTmp.c_str(), wBase.c_str())) {
                LOGW("[shaderMgr] #1960 snapshotLastGood: rename failed err=%lu\n",
                         GetLastError());
                removeDirRecursive(tmp);
                return 0;
            }
        } else {
            removeDirRecursive(tmp);
            return 0;
        }
    }
#else
    if (rename(tmp.c_str(), base.c_str()) != 0) {
        removeDirRecursive(tmp);
        return 0;
    }
#endif
    LOGI("[shaderMgr] #1960 last-good快照已推进 (%zu文件)\n", files.size());
    return (int)files.size();
}

int serveLastGood(bool on) {
    std::lock_guard<std::mutex> lk(g_mutex);
    initLocked();
    std::string base = snapshotBaseDir();
    if (on) {
        // engage: 标记开关 + 已加载的 GL粒子域 entry 立即覆盖(此后新加载的
        // entry 在 reloadEntryLocked 内覆盖 — 那里做**展开后内容**的精确
        // 比对: 快照存的是#include展开结果, 与原始文件直接比对会误报)。
        // 返回已加载且被覆盖的文件数(启动首调通常0=尚无entry加载, 真实
        // 变更数由 disengage 返回 — 语义: 精确、零额外IO)。
        g_serveLastGood = true;
        if (base.empty()) return 0;
        int n = 0;
        for (auto& kv : g_entries) {
            ShaderEntry& e = kv.second;
            if (!e.loaded ||
                e.relPath.rfind(kParticleDirPrefix, 0) != 0) continue;
            std::string snap;
            if (readFileUtf8Local(base + "/" + e.relPath, snap) && !snap.empty() &&
                snap != e.content) {
                e.content = std::move(snap);
                e.servedStale = true;
                n++;
            }
        }
        return n;
    }
    // disengage: 关开关(后续 reload 不再覆盖) → servedStale 的 entry 重读
    // 真实源码; 内容确有差异的标 dirty (**不标 contentChanged** → 派发按
    // inject-only语义=成功静默不toast: 该重建每次启动都会发生直到内容经
    // base init收敛, 逐次弹"已重载"是骚扰; 失败仍照常报错), 由 watcher
    // pollEvents(≤150ms+0.25s静默窗) 收组派发既有热重载管线(bg编译+adopt
    // 无缝换装)。返回内容确有差异的文件数。
    g_serveLastGood = false;
    int n = 0;
    for (auto& kv : g_entries) {
        ShaderEntry& e = kv.second;
        if (!e.servedStale) continue;
        e.servedStale = false;
        std::string old = std::move(e.content);
        e.content.clear();
        if (!reloadEntryLocked(e)) {
            e.content = std::move(old);   // 重读失败: 保留快照内容(显示继续)
            e.loaded = true;
            continue;
        }
        if (e.content != old) {
            e.dirty = true;
            n++;
        }
    }
    return n;
}

} // namespace shaderMgr
