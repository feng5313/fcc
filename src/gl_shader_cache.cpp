// ============================================================================
// gl_shader_cache — 实现
// ============================================================================
#include "gl_shader_cache.h"
#include "log.h"

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <chrono>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>
#include <atomic>
#include <mutex>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlwapi.h>
#endif

// GL 头由调用方通过 imgui_impl_opengl3_loader.h 引入;
// 但 imgui 的 loader 不含 GL_ARB_get_program_binary 扩展, 这里自己声明类型/常量
#include "imgui.h"
#define IMGUI_IMPL_OPENGL_LOADER_IMGUIL3W
#include "imgui_impl_opengl3.h"
#include "imgui_impl_opengl3_loader.h"

// program binary 扩展 (GL 4.1+, ARB_get_program_binary 或 ES3)
#ifndef GL_PROGRAM_BINARY_LENGTH
#define GL_PROGRAM_BINARY_LENGTH 0x8741
#endif
#ifndef GL_NUM_PROGRAM_BINARY_FORMATS
#define GL_NUM_PROGRAM_BINARY_FORMATS 0x87FE
#endif
#ifndef GL_PROGRAM_BINARY_FORMATS
#define GL_PROGRAM_BINARY_FORMATS 0x87FF
#endif
#ifndef GL_COMPUTE_SHADER
#define GL_COMPUTE_SHADER 0x91B9
#endif
#ifndef GL_VERTEX_SHADER
#define GL_VERTEX_SHADER 0x8B31
#endif
#ifndef GL_FRAGMENT_SHADER
#define GL_FRAGMENT_SHADER 0x8B30
#endif
// 自定义函数指针类型 (避开 loader 头里没有的 PFNGL...)
typedef void (*GLSC_GetProgramBinaryProc)(unsigned int program, GLsizei bufSize,
                                          GLsizei* length, GLenum* binaryFormat, void* binary);
typedef void (*GLSC_ProgramBinaryProc)(unsigned int program, GLenum binaryFormat,
                                      const void* binary, GLsizei length);

namespace fs = std::filesystem;

namespace glShaderCache {

namespace {

// ---- SHA1 (公域实现, 简化版) ----
struct Sha1Ctx {
    uint32_t h0 = 0x67452301, h1 = 0xEFCDAB89, h2 = 0x98BADCFE;
    uint32_t h3 = 0x10325476, h4 = 0xC3D2E1F0;
    uint64_t totalBits = 0;
    uint8_t buf[64];
    int bufLen = 0;
};

static inline uint32_t rotl(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

static void sha1ProcessBlock(Sha1Ctx& c, const uint8_t* p) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) |
               ((uint32_t)p[i*4+2] << 8) | ((uint32_t)p[i*4+3]);
    }
    for (int i = 16; i < 80; i++)
        w[i] = rotl(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);

    uint32_t a = c.h0, b = c.h1, cc = c.h2, d = c.h3, e = c.h4;
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & cc) | (~b & d);            k = 0x5A827999; }
        else if (i < 40) { f = b ^ cc ^ d;                     k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & cc) | (b & d) | (cc & d);  k = 0x8F1BBCDC; }
        else             { f = b ^ cc ^ d;                     k = 0xCA62C1D6; }
        uint32_t t = rotl(a, 5) + f + e + k + w[i];
        e = d; d = cc; cc = rotl(b, 30); b = a; a = t;
    }
    c.h0 += a; c.h1 += b; c.h2 += cc; c.h3 += d; c.h4 += e;
}

static void sha1Update(Sha1Ctx& c, const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    c.totalBits += (uint64_t)len * 8;
    while (len > 0) {
        int n = 64 - c.bufLen;
        if ((size_t)n > len) n = (int)len;
        memcpy(c.buf + c.bufLen, p, n);
        c.bufLen += n; p += n; len -= n;
        if (c.bufLen == 64) {
            sha1ProcessBlock(c, c.buf);
            c.bufLen = 0;
        }
    }
}

static std::string sha1Final(Sha1Ctx& c) {
    uint64_t bits = c.totalBits;
    uint8_t pad = 0x80;
    sha1Update(c, &pad, 1);
    uint8_t zero = 0;
    while (c.bufLen != 56) sha1Update(c, &zero, 1);
    uint8_t lenBytes[8];
    for (int i = 0; i < 8; i++) lenBytes[i] = (uint8_t)(bits >> (56 - 8*i));
    sha1Update(c, lenBytes, 8);
    if (c.bufLen) sha1ProcessBlock(c, c.buf);

    char hex[41];
    snprintf(hex, sizeof(hex), "%08x%08x%08x%08x%08x",
             c.h0, c.h1, c.h2, c.h3, c.h4);
    return hex;
}

// ---- 全局状态 ----
std::string g_cacheDir;
bool g_inited = false;
bool g_supported = false;
std::vector<unsigned int> g_binaryFormats;
std::atomic<int> g_hits{0};
std::atomic<int> g_misses{0};
// #1631 B4: 本次进程 touch 过的缓存 key（完整stem），pruneOrphans 判活用
// #8857: 后台GL编译线程与粒子worker可能并发 buildProgram — 加锁保护
std::set<std::string> g_touchedKeys;
std::mutex g_touchMtx;

// 在缓存目录里预先放好的 vendor/renderer/GL_VERSION 字符串, 用于哈希避免跨驱动/跨设备复用
std::string g_driverSig;

// #8884: 进程内程序复用 — 同key(内容寻址)程序对象仅构建一次(主+FS两粒子
// 系统同源源码各buildProgram一次, 旧版第二次重复磁盘读+glProgramBinary;
// 共享ctx上程序对象跨系统安全: 每系统每帧dispatch前自设uniform)。
// 失效: forgetProgram吊销(adopt换装删旧程序时调用) + 命中时glIsProgram
// 兜底校验(shutdown等外部直接glDeleteProgram的悬垂防御)。
std::map<std::string, unsigned int> g_memProgs;
std::mutex g_memMtx;

GLSC_GetProgramBinaryProc   pGetProgramBinary     = nullptr;
GLSC_ProgramBinaryProc      pProgramBinary        = nullptr;

// #1939(风主"1秒出鱼"): 源码编译优先模式 — 默认开。
// 实证: glProgramBinary直载虽快(~35ms)但程序首次dispatch必付驱动IL→SASS
// JIT(每进程每specialization 3~4.5s, 主+FS双系统~10s串行=启动黑洞/卡顿根因);
// 源码编译的程序SASS由NV驱动盘缓存(GLCache)承载, 命中时编译快且首次
// dispatch零JIT。gen期(build/install)全量源码编译即暖驱动缓存(机器级共享)。
// FCC_GLBIN=1 恢复旧binary直载路径(其它厂商驱动/GLCache不可用环境兜底)。
static bool g_sourceFirst = true;

void detectSupport() {
    g_supported = false;
    g_binaryFormats.clear();
    if (!pGetProgramBinary || !pProgramBinary) return;
    GLint nFormats = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &nFormats);
    if (nFormats <= 0) return;
    std::vector<GLint> formats(nFormats);
    glGetIntegerv(GL_PROGRAM_BINARY_FORMATS, formats.data());
    for (int f : formats) g_binaryFormats.push_back((unsigned int)f);
    g_supported = !g_binaryFormats.empty();
}

std::string defaultCacheDir() {
#ifdef _WIN32
    wchar_t wexe[MAX_PATH];
    if (GetModuleFileNameW(nullptr, wexe, MAX_PATH) > 0) {
        // Extract parent dir via wide string (Unicode-safe)
        std::wstring ws(wexe);
        size_t pos = ws.find_last_of(L'\\');
        if (pos != std::wstring::npos) {
            std::wstring dir = ws.substr(0, pos);
            dir += L"\\.cache\\shader_cache\\gl";
            int len = WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (len > 0) {
                std::string result(len - 1, 0);
                WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, result.data(), len, nullptr, nullptr);
                return result;
            }
        }
    }
#endif
    return ".cache/shader_cache/gl";
}

std::string driverSignature() {
    const char* vendor   = (const char*)glGetString(GL_VENDOR);
    const char* renderer = (const char*)glGetString(GL_RENDERER);
    const char* version  = (const char*)glGetString(GL_VERSION);
    std::string s;
    s += vendor   ? vendor   : "?";
    s += "|";
    s += renderer ? renderer : "?";
    s += "|";
    s += version  ? version  : "?";
    return s;
}

std::string cacheKey(const char* name,
                     int stageCount,
                     const unsigned int* types,
                     const char* const* sources) {
    Sha1Ctx c;
    sha1Update(c, g_driverSig.data(), g_driverSig.size());
    sha1Update(c, "|", 1);
    for (int i = 0; i < stageCount; i++) {
        sha1Update(c, &types[i], sizeof(types[i]));
        size_t n = strlen(sources[i]);
        sha1Update(c, sources[i], n);
        sha1Update(c, "\n", 1);
    }
    std::string h = sha1Final(c);
    // 用逻辑名做可读前缀, 哈希做唯一后缀
    std::string safeName = name ? name : "prog";
    for (auto& ch : safeName) {
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '_' || ch == '-'))
            ch = '_';
    }
    if (safeName.size() > 24) safeName = safeName.substr(0, 24);
    return safeName + "_" + h;
}

// 命中 cache 则装载并返回 program id; 否则返回 0
unsigned int tryLoadFromCache(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return 0;
    std::ostringstream ss; ss << in.rdbuf();
    std::string data = ss.str();
    if (data.size() < 8) return 0;

    // 文件格式: [4B format][4B length][payload]
    uint32_t format = 0, length = 0;
    memcpy(&format, data.data(), 4);
    memcpy(&length, data.data() + 4, 4);
    if ((size_t)length + 8 > data.size()) {
        // #8884诊断: 文件在但损坏 — 与"文件不存在"区分(跨ctx版本不匹配/
        // 写入中断都会走到这, 历史上被当作MISS掩盖)
        dbgPrint("[gl_shader_cache] LOADFAIL corrupt %s\n", path.c_str());
        return 0;
    }

    const void* payload = data.data() + 8;
    GLuint prog = glCreateProgram();
    if (!prog) {
        dbgPrint("[gl_shader_cache] LOADFAIL noctx %s\n", path.c_str());
        return 0;
    }
    pProgramBinary(prog, format, payload, length);

    // glProgramBinary 后必须查询 LINK_STATUS 确认真正可用
    GLint ok = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (ok != GL_TRUE) {
        // #8884诊断: blob被当前ctx拒绝(典型=保存方ctx与本ctx GL版本/格式
        // 不一致) — 打印以便区分"MISS(无文件)"与"有文件加载失败"
        dbgPrint("[gl_shader_cache] LOADFAIL rejected %s\n", path.c_str());
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

bool saveToCache(const std::string& path, unsigned int prog) {
    if (g_binaryFormats.empty()) return false;
    GLint length = 0;
    glGetProgramiv(prog, GL_PROGRAM_BINARY_LENGTH, &length);
    if (length <= 0) return false;
    std::vector<uint8_t> buf((size_t)length);
    GLenum format = 0;
    pGetProgramBinary(prog, length, nullptr, &format, buf.data());
    // 只写驱动支持的格式 (避免无效写入)
    bool formatOk = false;
    for (auto f : g_binaryFormats) if (f == format) { formatOk = true; break; }
    if (!formatOk) return false;

    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    uint32_t fmt = (uint32_t)format;
    uint32_t len = (uint32_t)length;
    out.write((const char*)&fmt, 4);
    out.write((const char*)&len, 4);
    out.write((const char*)buf.data(), length);
    return out.good();
}

// === #1822: 编译/链接失败原因缓存 (mutex保护, RPC经 lastBuildError() 查询;
// 此前失败只走 dbgPrint 调试器通道, 无 debugger 时无法获知失败原因) ===
static std::mutex g_errMu;
static std::string g_lastBuildError;
// #1869: 累计编译/链接失败次数(gen-shader-cache退出码消费) — GLSL语法
// 错误此前只走dbgPrint调试器通道+不改退出码, 安装器/build静默吞错
// (风主: "静默安装是不需要手动操作, 不是让你不打印错误!" — 坏shader
// 被静默安装, 用户重启后粒子全灭只剩雨特效, 控制台全程零报错)。
static int g_errorCount = 0;

// label: 程序名或源文件路径(调用方传入), 失败文本报 "who [label]: log"
// (#1958 风主: 报错必须带出错文件路径; 旧格式裸 "compile error: <log>"
// 无任何定位信息)。
static void setBuildError(const char* label, const char* who, const char* log) {
    std::lock_guard<std::mutex> lk(g_errMu);
    g_lastBuildError = std::string(who) +
                       ((label && *label) ? (" [" + std::string(label) + "]") : "") +
                       ": " + log;
    ++g_errorCount;
}

// 后备: 运行时编译 + 链接 (与原 compileShader/linkProgram 等价)
// srcLabels: 各 stage 源文件路径(可null, 对应stage退回name) — 失败定位用
unsigned int buildByCompile(int stageCount,
                            const unsigned int* types,
                            const char* const* sources,
                            const char* name,
                            const char* const* srcLabels) {
    std::vector<GLuint> shaders;
    shaders.reserve(stageCount);
    for (int i = 0; i < stageCount; i++) {
        GLuint s = glCreateShader(types[i]);
        glShaderSource(s, 1, &sources[i], nullptr);
        glCompileShader(s);
        GLint ok = GL_FALSE;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[4096];
            glGetShaderInfoLog(s, sizeof(log), nullptr, log);
            dbgPrint("[gl_shader_cache] compile error(%s):\n%s\n",
                     (srcLabels && srcLabels[i]) ? srcLabels[i]
                                                 : (name ? name : "?"),
                     log);
            setBuildError((srcLabels && srcLabels[i]) ? srcLabels[i] : name,
                          "compile error", log);
            glDeleteShader(s);
            for (GLuint sh : shaders) glDeleteShader(sh);
            return 0;
        }
        shaders.push_back(s);
    }
    GLuint prog = glCreateProgram();
    for (GLuint s : shaders) glAttachShader(prog, s);
    glLinkProgram(prog);
    GLint ok = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        dbgPrint("[gl_shader_cache] link error(%s):\n%s\n",
                 name ? name : "?", log);
        setBuildError(name, "link error", log);
        glDeleteProgram(prog);
        prog = 0;
    }
    for (GLuint s : shaders) glDeleteShader(s);
    return prog;
}

} // namespace

void init() {
    if (g_inited) return;
    g_inited = true;

    // #1939: 源码优先模式环境开关(FCC_GLBIN=1 → 旧binary直载行为)
    if (const char* v = getenv("FCC_GLBIN"))
        if (*v && atoi(v) == 1) g_sourceFirst = false;

    // 通过 imgl3w 拿 program binary 扩展入口 (loader 没内置, 手动 getProcAddress)
    pGetProgramBinary = (GLSC_GetProgramBinaryProc)imgl3wGetProcAddress("glGetProgramBinary");
    pProgramBinary    = (GLSC_ProgramBinaryProc)imgl3wGetProcAddress("glProgramBinary");

    if (g_cacheDir.empty()) g_cacheDir = defaultCacheDir();
    g_driverSig = driverSignature();
    detectSupport();

    dbgPrint("[gl_shader_cache] dir=%s supported=%d formats=%zu driver=%s mode=%s\n",
             g_cacheDir.c_str(), (int)g_supported, g_binaryFormats.size(),
             g_driverSig.c_str(), g_sourceFirst ? "source-first" : "binary-load");
}

void setCacheDir(const char* dir) {
    if (dir && *dir) g_cacheDir = dir;
}

unsigned int buildProgram(const char* name,
                          int stageCount,
                          const unsigned int* shaderTypes,
                          const char* const* shaderSources,
                          const char* const* srcLabels) {
    if (!g_inited) init();

    // #1771: 源码指针判空 — shaderMgr::getSource 对缺失文件返回 nullptr
    // (部署错误, 如安装目录漏 shader 文件), 旧代码直接进 cacheKey 的
    // strlen(nullptr) → 0xC0000005 崩溃(fcc.exe+0x51ECF1, 复现于安装版
    // cs_defrag.glsl 未部署)。此处提前拦截: 报清晰错误并返回 0, 让调用方
    // (如 ParticleSystem::init) 走既有的优雅失败路径(shutdown + return
    // false → "粒子系统初始化失败(不影响主功能)")。
    for (int i = 0; i < stageCount; i++) {
        if (!shaderSources || !shaderSources[i]) {
            dbgPrint("[gl_shader_cache] ERROR %s: shader source %d is NULL "
                     "(shader file missing/unreadable — deployment error)\n",
                     name ? name : "?", i);
            return 0;
        }
    }

    // cache key + 文件路径
    std::string key = cacheKey(name, stageCount, shaderTypes, shaderSources);
    std::string path = g_cacheDir + "\\" + key + ".bin";
    {   // #8857: 多线程(粒子worker/GL后台编译线程)并发保护
        std::lock_guard<std::mutex> lk(g_touchMtx);
        g_touchedKeys.insert(key);  // #1631 B4: 记录在案（pruneOrphans 判活）
    }
    // 0) #8884: 进程内复用 — 同key程序已存在且仍有效 → 直接返回同一对象
    {
        std::lock_guard<std::mutex> lk(g_memMtx);
        auto it = g_memProgs.find(key);
        if (it != g_memProgs.end()) {
            if (it->second != 0 && glIsProgram(it->second)) {
                dbgPrint("[gl_shader_cache] MEM %s (%s)\n",
                         name ? name : "?", key.c_str());
                return it->second;
            }
            g_memProgs.erase(it);   // 悬垂(外部已删): 吊销后走正常构建
        }
    }
    // #8857(风主#8874"失败toast报具体错误"): lastBuildError 改粘性 — 仅在
    // 失败时覆写, 成功不清空。旧"每次构建前清空"在批量构建(13程序)中把
    // 先失败程序的infoLog擦掉, 调用方(hot_reload失败上报/系统级setReloadError)
    // 读到空串=toast"(无错误详情)"。调用方以 buildProgram 返回值判定成败,
    // 粘性串仅在失败路径被读取。

    // 1) 尝试命中
    // #1939: source-first模式跳过binary直载 — blob加载快但首次dispatch必付
    // 驱动IL→SASS JIT(每进程~10s串行); 源码编译在驱动GLCache热时同样快且
    // 零JIT。blob读写仅在FCC_GLBIN=1(legacy)模式下进行。
    if (g_supported && !g_sourceFirst) {
        if (unsigned int prog = tryLoadFromCache(path)) {
            g_hits.fetch_add(1);
            {   // #8884: 记入进程内复用表
                std::lock_guard<std::mutex> lk(g_memMtx);
                g_memProgs[key] = prog;
            }
            dbgPrint("[gl_shader_cache] HIT %s (%s)\n", name ? name : "?" , key.c_str());
            return prog;
        }
    }

    // 2) 未命中 → 编译 + 链接
    {
        // #1939: 源码编译计时(诊断驱动GLCache健康度 — 冷缓存时physics级
        // 大程序可达数十秒, 热时应<300ms; 超阈值打印提示重跑gen暖缓存)
        auto tC0 = std::chrono::steady_clock::now();
        g_misses.fetch_add(1);
        unsigned int prog = buildByCompile(stageCount, shaderTypes, shaderSources,
                                           name, srcLabels);
        double cMs = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - tC0).count();
        if (!prog) return 0;
        if (g_sourceFirst && cMs > 500.0)
            dbgPrint("[gl_shader_cache] SRC slow %s %.0fms (driver cache cold? "
                     "run --gen-shader-cache to warm)\n",
                     name ? name : "?", cMs);
        else
            dbgPrint("[gl_shader_cache] SRC %s %.1fms\n", name ? name : "?", cMs);
        {   // #8884: 记入进程内复用表
            std::lock_guard<std::mutex> lk(g_memMtx);
            g_memProgs[key] = prog;
        }

        // 3) 写 cache (失败不影响返回; 仅legacy binary模式 — source-first下
        //    blob无消费者, 免除每次启动的getProgramBinary序列化+盘写开销)
        if (g_supported && !g_sourceFirst) {
            if (saveToCache(path, prog)) {
                dbgPrint("[gl_shader_cache] MISS→WRITE %s (%s)\n", name ? name : "?", key.c_str());
            } else {
                dbgPrint("[gl_shader_cache] MISS→NOWRITE %s (%s)\n", name ? name : "?", key.c_str());
            }
        }
        return prog;
    }
}

unsigned int buildProgramVSFS(const char* name, const char* vsSrc, const char* fsSrc,
                              const char* vsLabel, const char* fsLabel) {
    unsigned int types[2] = { GL_VERTEX_SHADER, GL_FRAGMENT_SHADER };
    const char* srcs[2] = { vsSrc, fsSrc };
    const char* labels[2] = { vsLabel, fsLabel };
    return buildProgram(name, 2, types, srcs,
                        (vsLabel || fsLabel) ? labels : nullptr);
}

// #8884: 吊销进程内复用条目(调用方删除program对象时同步调用, 防悬垂)
void forgetProgram(unsigned int prog) {
    if (!prog) return;
    std::lock_guard<std::mutex> lk(g_memMtx);
    for (auto it = g_memProgs.begin(); it != g_memProgs.end();) {
        if (it->second == prog) it = g_memProgs.erase(it);
        else ++it;
    }
}

unsigned int buildProgramCS(const char* name, const char* csSrc,
                            const char* srcLabel) {
    unsigned int type = GL_COMPUTE_SHADER;
    return buildProgram(name, 1, &type, &csSrc, srcLabel ? &srcLabel : nullptr);
}

std::string keyFor(const char* name,
                   int stageCount,
                   const unsigned int* shaderTypes,
                   const char* const* shaderSources) {
    if (!g_inited) init();
    for (int i = 0; i < stageCount; i++) {
        if (!shaderSources || !shaderSources[i]) return std::string();
    }
    return cacheKey(name, stageCount, shaderTypes, shaderSources);
}

std::string keyForVSFS(const char* name, const char* vsSrc, const char* fsSrc) {
    unsigned int types[2] = { GL_VERTEX_SHADER, GL_FRAGMENT_SHADER };
    const char* srcs[2] = { vsSrc, fsSrc };
    return keyFor(name, 2, types, srcs);
}

std::string keyForCS(const char* name, const char* csSrc) {
    unsigned int type = GL_COMPUTE_SHADER;
    return keyFor(name, 1, &type, &csSrc);
}

int hitCount()  { return g_hits.load(); }
int missCount() { return g_misses.load(); }

const char* lastBuildError() {
    std::lock_guard<std::mutex> lk(g_errMu);
    return g_lastBuildError.c_str();
}

// #1869: 本次进程累计编译/链接失败次数 — gen-shader-cache 以此区分
// "GLSL语法错误"(应阻塞构建/安装并打印, 退出码3)与"GPU上下文资源竞争
// 偶发崩溃"(#1708容错, 退出码2不阻塞)。
int errorCount() {
    std::lock_guard<std::mutex> lk(g_errMu);
    return g_errorCount;
}

// #1631 B4→#8884(语义重构): 清理陈旧缓存。
// 旧实现"删除本次进程未touch过的.bin"在多场景/多扩展现实下是错的:
// gen只跑默认场景, 运行期会按sidecar/扩展注入生成**同族不同key**的变体
// (emit/physics每场景不同注入=不同SHA1)与懒加载程序 — gen碰不到≠孤儿,
// 误删后每次安装/构建首跑必冷编译(#8884"每次几十秒才出鱼"结构性根因)。
// 新语义: 按文件年龄淘汰(>7天未改动才删)。源码变更产生的旧hash孤儿
// 仍会老化出局, 增长有界; 运行期写入的有效bin永不被构建流程误删。
// 返回删除的文件数。
int pruneOrphans() {
    if (g_cacheDir.empty()) return 0;
    int removed = 0;
    namespace fs = std::filesystem;
    namespace chrono = std::chrono;
    // 7天阈值: 覆盖"源码高频迭代期旧hash堆积"清理需求, 同时保证
    // 同一台机器近一周内任何场景/分辨率组合写入的bin全部保留。
    using FTime = fs::file_time_type;
    const FTime::duration kMaxAge = std::chrono::hours(24 * 7);
    FTime now = FTime::clock::now();
    std::error_code ec;
    for (auto it = fs::directory_iterator(g_cacheDir, ec);
         it != fs::directory_iterator(); it.increment(ec)) {
        if (ec) break;
        if (!it->is_regular_file(ec)) continue;
        auto p = it->path();
        if (p.extension() != ".bin") continue;
        auto lwt = fs::last_write_time(p, ec);
        if (ec) continue;
        if (now - lwt < kMaxAge) continue;   // 未过期: 保留(可能被其他场景使用)
        if (fs::remove(p, ec)) {
            removed++;
            dbgPrint("[gl_shader_cache] prune aged %s\n",
                     p.stem().string().c_str());
        } else {
            ec.clear();
        }
    }
    return removed;
}

} // namespace glShaderCache
