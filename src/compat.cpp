// ============================================================================
// compat.cpp — P7 版本兼容管理实现（docs/data-compatibility-refine.md §8 / R9）
//
// 纯逻辑：仅依赖 nlohmann/json 与标准库（无 log.cpp/Env 依赖），可同时编入
// fcc.exe、fcc_lua_plugin.dll 与单测 harness。调用方负责日志与 UI。
// ============================================================================
#include "compat.h"
#include <charconv>
#include "fcp_str.h"      // P5(#2859): FCP纯字符串编解码(本TU实现, 单测直测)
#include "image_meta.h"   // P7 读收口: 内嵌元数据迁移版读接口(本TU实现)

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace compat {

// ============================================================================
// fcc.json 迁移链（kSteps）
// ============================================================================
// v0 → v1：引入 config_version 字段本身 + update 节默认值（P5 §5.2 定义：
// remind_enabled=true / auto_enabled=false / last_check=0）。
// 只增改留：已存在的键一律不动（用户自定义值优先）；不触碰 airwave/sway
// 局部 version（独立领域版本语义，见 compat.h 注释）与任何未知键。
static bool stepConfigV0toV1(nlohmann::json& j) {
    if (!j.is_object()) return false;
    if (!j.contains("update") || !j["update"].is_object()) {
        // update 缺失或被非对象占用：缺失→新建；非对象→保留原值在旁路不覆盖
        // （铁律禁删：非对象原值不删，仅当缺失时补默认节）。
        if (!j.contains("update")) j["update"] = nlohmann::json::object();
        else return true; // update 存在但非对象：不动，后续 jsonToConfig 读取时容错
    }
    nlohmann::json& u = j["update"];
    if (!u.contains("remind_enabled")) u["remind_enabled"] = true;
    if (!u.contains("auto_enabled")) u["auto_enabled"] = false;
    if (!u.contains("last_check")) u["last_check"] = 0;
    return true;
}

static const Step kStepsArr[] = {
    {0, 1, &stepConfigV0toV1},
};

const Step* kSteps() { return kStepsArr; }
size_t kStepCount() { return sizeof(kStepsArr) / sizeof(kStepsArr[0]); }

// ============================================================================
// .fcc.json 迁移链（kMetaSteps）
// v0 → v1：引入 meta_version 字段本身（无其他结构变更；字段落章由
// migrateImageMeta 统一完成，步骤体恒等——真实记录版本语义，未来
// meta 结构变更在此追加 {1,2,&fn} 等）。
// ============================================================================
static bool stepMetaV0toV1(nlohmann::json& j) {
    return j.is_object();
}

static const Step kMetaStepsArr[] = {
    {0, 1, &stepMetaV0toV1},
};

const Step* kMetaSteps() { return kMetaStepsArr; }
size_t kMetaStepCount() { return sizeof(kMetaStepsArr) / sizeof(kMetaStepsArr[0]); }

// ============================================================================
// 泛型迁移执行器
// ============================================================================
int migrateWithChain(nlohmann::json& j, int fromVer, const Step* steps, size_t count) {
    if (fromVer < 0) return -1;

    // 计算链尾版本（空链 = fromVer 即最终版本）
    int chainEnd = fromVer;
    for (size_t i = 0; i < count; i++) chainEnd = std::max(chainEnd, steps[i].to);

    int cur = fromVer;
    bool ran = false;
    while (cur < chainEnd) {
        // 找 cur → next 的步骤
        const Step* st = nullptr;
        for (size_t i = 0; i < count; i++) {
            if (steps[i].from == cur) { st = &steps[i]; break; }
        }
        if (!st) return -2; // 链断裂：cur 有更高目标但无出边（注册表被破坏）
        if (st->to <= st->from) return -2; // 非单调步骤，拒绝执行

        // 快照 → 执行 → 失败还原（不写回损坏数据）
        nlohmann::json snapshot = j;
        if (!st->fn(j)) {
            j = std::move(snapshot);
            return -3;
        }
        cur = st->to;
        ran = true;
    }
    (void)ran; // 空链/已最新时无步骤执行，原样返回
    return cur;
}

// ============================================================================
// fcc.json
// ============================================================================
static std::atomic<int> g_lastConfigVersion{0};

int lastConfigVersion() { return g_lastConfigVersion.load(std::memory_order_relaxed); }

static int readVersionField(const nlohmann::json& j, const char* key) {
    // 容错读取：缺失/非数字/负数 → 0（损坏版本号按最老版本迁移修复）
    if (!j.is_object()) return 0;
    auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return 0;
    long long v = it->get<long long>();
    if (v < 0 || v > 0x7FFFFFFF) return 0;
    return (int)v;
}

int migrateConfigJson(nlohmann::json& j) {
    if (!j.is_object()) return 0; // 空/损坏：交给调用方既有容错，不迁移
    int from = readVersionField(j, "config_version");
    int r = migrateWithChain(j, from, kSteps(), kStepCount());
    if (r < 0) return r;
    j["config_version"] = r; // 落章（幂等：已是 r 时值不变）
    g_lastConfigVersion.store(r, std::memory_order_relaxed);
    return r;
}

// ============================================================================
// .fcc.json（图片元数据）
// ============================================================================
// v0 已知键集（v1 之前 fcc 写出的全部顶层键；用于键集特征推断与单测锚定）
static const char* kMetaV0KnownKeys[] = {
    "ts", "rotation", "vr_stereo_mode", "curves", "undo", "redo",
    "physics", "airwave", "settings", "music_cover_label", "particle", "particles",
};

int inferImageMetaVersion(const nlohmann::json& j) {
    if (!j.is_object()) return 0;
    if (j.contains("meta_version")) {
        // 合法版本字段优先；损坏值（字符串/负数）容错按 v0 走链修复
        return readVersionField(j, "meta_version");
    }
    // 缺失 meta_version：v1 的键集特征即 meta_version 字段本身（v1 无其他
    // 新增键）→ 一律推断 v0。未知键（如 user_future_thing）不参与推断。
    // 未来版本引入特征键时在此扩展：含 vN 特征键 → 推断 vN-1 起迁移。
    (void)kMetaV0KnownKeys;
    return 0;
}

int migrateImageMeta(nlohmann::json& j) {
    if (!j.is_object()) return 0;
    int from = inferImageMetaVersion(j);
    int r = migrateWithChain(j, from, kMetaSteps(), kMetaStepCount());
    if (r < 0) return r;
    j["meta_version"] = r; // 落章
    return r;
}

// ============================================================================
// FCP stack.xml 版本
// ============================================================================
int stackXmlFccVersion(const std::string& stackXml) {
    // 定位根元素 <image 开始标签（跳过 <?xml ...?> 声明），在标签内找
    // fcc_version="N"（边界限定：前一字符须为空白或 '<'，防子串误匹配）
    size_t pos = stackXml.find("<image");
    if (pos == std::string::npos) return kFcpFormatVersion; // 无根元素=非stack.xml，按v1
    size_t tagEnd = stackXml.find('>', pos);
    if (tagEnd == std::string::npos) return kFcpFormatVersion;
    std::string tag = stackXml.substr(pos, tagEnd - pos + 1);

    const std::string pat = "fcc_version=\"";
    size_t vp = 0;
    while ((vp = tag.find(pat, vp)) != std::string::npos) {
        if (vp == 0 || tag[vp - 1] == ' ' || tag[vp - 1] == '\t' ||
            tag[vp - 1] == '\n' || tag[vp - 1] == '\r' || tag[vp - 1] == '<')
            break;
        vp += 1;
    }
    if (vp == std::string::npos) return kFcpFormatVersion; // 缺失=历史文件→v1
    size_t vs = vp + pat.size();
    size_t ve = tag.find('"', vs);
    if (ve == std::string::npos) return kFcpFormatVersion;
    std::string val = tag.substr(vs, ve - vs);
    char* endp = nullptr;
    long v = std::strtol(val.c_str(), &endp, 10);
    if (endp == val.c_str() || *endp != '\0' || v < 0 || v > 0x7FFFFFFF)
        return kFcpFormatVersion; // 损坏值容错按 v1
    return (int)v;
}

bool stampFcpMetadataFormatVersion(const std::string& metaJson, std::string& out) {
    if (metaJson.empty()) { out = metaJson; return false; }
    nlohmann::json j = nlohmann::json::parse(metaJson, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        out = metaJson; // 损坏/非对象：原样保留（调用方仍写出，不破坏既有数据）
        return false;
    }
    j["format_version"] = kFcpFormatVersion;
    out = j.dump();
    return true;
}

// ---- (#3046) 图层 offset 偏移属性编解码 --------------------------------------
std::string formatFccOffAttrs(float offX, float offY) {
    // 双 0 → 空串：属性整体省略（默认值），旧档/未偏移工程字节级不变
    if (offX == 0.f && offY == 0.f) return std::string();
    char buf[96];
    std::snprintf(buf, sizeof(buf), " fcc_offX=\"%.9g\" fcc_offY=\"%.9g\"", offX, offY);
    return std::string(buf);
}

bool parseFccOffAttrs(const std::string& layerTag, float& outX, float& outY) {
    bool any = false;
    auto getAttr = [&](const char* key, float& outVal) {
        // 边界精确匹配（同 loadFcpFrameMetas #15188 口径）: 前置空格 + key="
        const std::string pat = std::string(" ") + key + "=\"";
        auto p = layerTag.find(pat);
        if (p == std::string::npos) return;
        auto e = layerTag.find('"', p + pat.size());
        if (e == std::string::npos) return;
        std::string val = layerTag.substr(p + pat.size(), e - p - pat.size());
        outVal = 0.f;   // 损坏值容错: from_chars 前缀解析(失败保持0)
        std::from_chars(val.data(), val.data() + val.size(), outVal);
        any = true;
    };
    getAttr("fcc_offX", outX);
    getAttr("fcc_offY", outY);
    return any;
}

// ============================================================================
// Lua 脚本头 `-- fcc-api: >=N [<=M]` 声明解析
// ============================================================================
LuaApiDecl parseLuaApiDecl(const std::string& scriptHead) {
    LuaApiDecl d;
    size_t start = 0;
    while (start < scriptHead.size()) {
        size_t eol = scriptHead.find('\n', start);
        std::string line = scriptHead.substr(
            start, (eol == std::string::npos ? scriptHead.size() : eol) - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();

        // 去除行首空白
        size_t nc = line.find_first_not_of(" \t");
        std::string trimmed = (nc == std::string::npos) ? "" : line.substr(nc);

        // 空行：仍在头部区，继续
        if (trimmed.empty()) { start = (eol == std::string::npos) ? scriptHead.size() : eol + 1; continue; }
        // 注释行：检查 fcc-api 声明
        if (trimmed.rfind("--", 0) == 0) {
            size_t ap = trimmed.find("fcc-api:");
            if (ap != std::string::npos) {
                std::string rest = trimmed.substr(ap + 8); // "fcc-api:" 之后
                bool gotMin = false, gotMax = false;
                int mn = 0, mx = 0;
                // 反复解析 >=N 与 <=M 片段
                size_t p = 0;
                while (p < rest.size()) {
                    size_t ge = rest.find(">=", p);
                    size_t le = rest.find("<=", p);
                    size_t use = std::string::npos; bool isMin = false;
                    if (ge != std::string::npos && (le == std::string::npos || ge < le)) {
                        use = ge; isMin = true;
                    } else if (le != std::string::npos) {
                        use = le; isMin = false;
                    } else break;
                    const char* s = rest.c_str() + use + 2;
                    char* endp = nullptr;
                    long v = std::strtol(s, &endp, 10);
                    if (endp == s || v < 0) {
                        d.has = true; d.malformed = true;
                        return d; // 数字无法解析：malformed（宿主日志告警后放行）
                    }
                    if (isMin) { mn = (int)v; gotMin = true; }
                    else { mx = (int)v; gotMax = true; }
                    p = (size_t)(endp - rest.c_str());
                }
                if (!gotMin) {
                    // 只有 <=M（无下限）合法：has=true, minVer=0
                    d.has = true;
                    d.minVer = 0;
                    d.maxVer = gotMax ? mx : 0;
                    return d;
                }
                d.has = true;
                d.minVer = mn;
                d.maxVer = gotMax ? mx : 0;
                return d;
            }
            // 普通注释行：继续扫描头部区
            start = (eol == std::string::npos) ? scriptHead.size() : eol + 1;
            continue;
        }
        // 首个非注释非空行：头部区结束，未声明
        break;
    }
    return d; // has=false
}

} // namespace compat

// ============================================================================
// P7 读收口 — 内嵌元数据(JPEG APP2/PNG tEXt/.fcc metadata.json)JSON串迁移
// （实现于本TU: image_meta.cpp 被编入 mpv 插件须保持零 nlohmann 依赖;
//   本函数纯字符串变换不依赖 image_meta 任何符号, lua 插件链接安全;
//   读侧包装(readMeta×迁移)由调用方 curve.cpp 组合——主体链接两者）
// ============================================================================
namespace image_meta {

// 解析失败/非对象/"{}"空壳原样返回(调用方空判断语义不变);
// 版本有推进才重dump, 未变化返回原文(热路径零额外序列化开销)。
std::string migrateJsonString(const std::string& raw) {
    if (raw.empty() || raw == "{}") return raw;
    nlohmann::json j = nlohmann::json::parse(raw, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return raw;
    int before = compat::inferImageMetaVersion(j);
    int after = compat::migrateImageMeta(j);
    if (after < 0 || after == before) return raw;  // 失败/未变: 原样
    return j.dump();
}

} // namespace image_meta

// ============================================================================
// FCP 纯字符串编解码 — 自 fcp_format.cpp 迁入（#2859 P5: 供单测直测；
// fcp_format.h 经 fcp_str.h 重导出，既有消费者零改动；实现仅依赖标准库；
// namespace fcp 与原 fcp_format.h 声明一致）
// ============================================================================
namespace fcp {
// (#2820/#13997) fcc_vstyle串解析: 每线框一段('|'分隔), 段内分号字段位置固定:
// (#2830) 边线参数结构同画笔参数, 新格式:
// size;hard;op;shape;fill;r,g,b,a;r,g,b,a;r,g,b,a;x1,y1,x2,y2 — 缺项保持默认
static void splitSemi(const std::string& s, std::vector<std::string>& out) {
    out.clear();
    size_t pos = 0;
    while (pos <= s.size()) {
        auto p = s.find(';', pos);
        if (p == std::string::npos) { out.push_back(s.substr(pos)); break; }
        out.push_back(s.substr(pos, p - pos));
        pos = p + 1;
    }
}
// (#3199) 段内逗号子字段切分(feDropShadow段30)
static void splitComma(const std::string& s, std::vector<std::string>& out) {
    out.clear();
    size_t pos = 0;
    while (pos <= s.size()) {
        auto p = s.find(',', pos);
        if (p == std::string::npos) { out.push_back(s.substr(pos)); break; }
        out.push_back(s.substr(pos, p - pos));
        pos = p + 1;
    }
}
static void parseRGBA(const std::string& s, unsigned char out4[4]) {
    int v[4] = {out4[0], out4[1], out4[2], out4[3]};
    size_t pos = 0, idx = 0;
    while (idx < 4 && pos <= s.size()) {
        auto p = s.find(',', pos);
        std::string tok = (p == std::string::npos) ? s.substr(pos) : s.substr(pos, p - pos);
        v[idx++] = std::atoi(tok.c_str());
        if (p == std::string::npos) break;
        pos = p + 1;
    }
    for (int i = 0; i < 4; i++) out4[i] = (unsigned char)std::clamp(v[i], 0, 255);
}

// (#3037 #15372) SVG语义旁路段解析 — svg=1时固定段12..25(开发阶段无旧档兼容):
//   12:svg 13:fillRule 14:cap 15:join 16:paintOrder 17:spread
//   18:miter 19:dashOff 20:dashCount 21:dash×8(未用=0)
//   22:nstops,pos×n,r,g,b,a×n    (填充渐变全stop表, n≤16)
//   23:snstops,pos×n,rgba×n      (描边渐变全stop表)
//   24:hasFx,fx+8,fy+8            (+8偏移保非负 → token转义(';'→'_',','→'-')无歧义)
//   25:smode,sgx0,sgy0,sgx1,sgy1  (描边渐变端点归一化)
static void parseFloats(const std::string& s, float* out, int maxN) {
    int n = 0; size_t pos = 0;
    while (n < maxN && pos <= s.size()) {
        auto p = s.find(',', pos);
        std::string tok = (p == std::string::npos) ? s.substr(pos) : s.substr(pos, p - pos);
        out[n++] = (float)std::atof(tok.c_str());
        if (p == std::string::npos) break;
        pos = p + 1;
    }
}
static void parseSvgStops(const std::string& s, FcpVectorStyle& st, bool stroke) {
    float v[1 + 3 * FcpVectorStyle::kMaxStops];   // n + (pos×n + rgba×4×n) ≤ 1+16+64=81
    int got = 0; size_t pos = 0;
    while (got < (int)(sizeof v / sizeof v[0]) && pos <= s.size()) {
        auto p = s.find(',', pos);
        std::string tok = (p == std::string::npos) ? s.substr(pos) : s.substr(pos, p - pos);
        v[got++] = (float)std::atof(tok.c_str());
        if (p == std::string::npos) break;
        pos = p + 1;
    }
    int n = got > 0 ? std::clamp((int)v[0], 0, FcpVectorStyle::kMaxStops) : 0;
    if (stroke) {
        st.snstops = n;
        for (int i = 0; i < n && 1 + i < got; i++) st.sstopPos[i] = std::clamp(v[1 + i], 0.f, 1.f);
        for (int i = 0; i < n && 1 + n + i * 4 + 3 < got; i++)
            for (int k = 0; k < 4; k++)
                st.sstopCol[i * 4 + k] = (unsigned char)std::clamp((int)v[1 + n + i * 4 + k], 0, 255);
    } else {
        st.nstops = n;
        for (int i = 0; i < n && 1 + i < got; i++) st.stopPos[i] = std::clamp(v[1 + i], 0.f, 1.f);
        for (int i = 0; i < n && 1 + n + i * 4 + 3 < got; i++)
            for (int k = 0; k < 4; k++)
                st.stopCol[i * 4 + k] = (unsigned char)std::clamp((int)v[1 + n + i * 4 + k], 0, 255);
    }
}
static void parseSvgBypass(const std::vector<std::string>& f, FcpVectorStyle& st) {
    if (f.size() <= 12) return;
    int svgFlags = std::atoi(f[12].c_str());
    st.svg = (svgFlags & 1) ? 1 : 0;
    st.sibling = (svgFlags & 2) ? 1 : 0;   // (#3037) bit1=同源曲线标记
    if (!st.svg || f.size() <= 20) return;
    st.fillRule = std::clamp(std::atoi(f[13].c_str()), 0, 1);
    st.cap = std::clamp(std::atoi(f[14].c_str()), 0, 2);
    st.join = std::clamp(std::atoi(f[15].c_str()), 0, 2);
    st.paintOrder = std::atoi(f[16].c_str());
    st.spread = std::clamp(std::atoi(f[17].c_str()), 0, 2);
    st.miter = (float)std::atof(f[18].c_str());
    st.dashOff = (float)std::atof(f[19].c_str());
    st.dashCount = std::clamp(std::atoi(f[20].c_str()), 0, 8);
    if (f.size() > 21) parseFloats(f[21], st.dash, 8);
    if (f.size() > 22) parseSvgStops(f[22], st, false);
    if (f.size() > 23) parseSvgStops(f[23], st, true);
    if (f.size() > 24) {
        float v[3] = {0.f, -8.f, -8.f};
        parseFloats(f[24], v, 3);
        if (v[0] != 0.f) { st.fx = v[1] - 8.f; st.fy = v[2] - 8.f; }
    }
    if (f.size() > 25) {
        float v[5] = {0.f, 0.f, 0.f, 1.f, 1.f};
        parseFloats(f[25], v, 5);
        st.smode = std::clamp((int)v[0], 0, 1);
        for (int i = 0; i < 4; i++) st.sgx[i] = v[1 + i];
    }
    if (f.size() > 26) st.glowSigma = std::max(0.f, (float)std::atof(f[26].c_str()));   // (#3182④) 辉光σ
    if (f.size() > 27) st.furScale = std::max(0.f, (float)std::atof(f[27].c_str()));   // (#3182①) 毛绒振幅
    if (f.size() > 28) st.furFreq = std::max(0.f, (float)std::atof(f[28].c_str()));    // (#3182①) 毛绒频率
    if (f.size() > 29) {                                                              // (#3196) numOctaves
        int o = atoi(f[29].c_str());
        if (o >= 1 && o <= 5) st.furOct = o;
    }
    if (f.size() > 30) {                                    // (#3199) feDropShadow段30
        // sigma;dx+8;dy+8;r,g,b,a;group(dx/dy+8偏移编码带符号, 见format侧)
        std::vector<std::string> g;
        splitComma(f[30], g);
        auto numF = [&g](size_t i) { return i < g.size() ? (float)std::atof(g[i].c_str()) : 0.f; };
        st.shadowSigma = std::max(0.f, numF(0));
        st.shadowDx = numF(1) - 8.f;
        st.shadowDy = numF(2) - 8.f;
        if (g.size() >= 7) {
            st.shadowCol[0] = (unsigned char)std::clamp(atoi(g[3].c_str()), 0, 255);
            st.shadowCol[1] = (unsigned char)std::clamp(atoi(g[4].c_str()), 0, 255);
            st.shadowCol[2] = (unsigned char)std::clamp(atoi(g[5].c_str()), 0, 255);
            st.shadowCol[3] = (unsigned char)std::clamp(atoi(g[6].c_str()), 0, 255);
        }
        st.shadowGroup = g.size() >= 8 ? atoi(g[7].c_str()) : 0;
    }
    if (f.size() > 31) st.furSeed = atoi(f[31].c_str());    // (#3199) feTurbulence seed
    {   // (#3208取证) 首个sigma>0成员的f[30]原文+解码值(col alpha丢失定位)
        static bool s_dumped2 = false;
        if (!s_dumped2 && st.shadowSigma > 0.01f) {
            s_dumped2 = true;
            fprintf(stderr, "[shadowdbg] 成员f[30]='%s' 解码sig=%.2f dx=%.1f dy=%.1f "
                    "col=%d,%d,%d,%d grp=%d\n", f[30].c_str(), st.shadowSigma,
                    st.shadowDx, st.shadowDy, st.shadowCol[0], st.shadowCol[1],
                    st.shadowCol[2], st.shadowCol[3], st.shadowGroup);
        }
    }
}
void parseFccVStyleAttr(const std::string& s, std::vector<FcpVectorStyle>& out) {
    out.clear();
    if (s.empty()) return;
    size_t pos = 0;
    while (pos <= s.size()) {
        auto pipe = s.find('|', pos);
        std::string one = (pipe == std::string::npos) ? s.substr(pos) : s.substr(pos, pipe - pos);
        std::vector<std::string> f;
        splitSemi(one, f);   // 期望9字段(未闭合尾段可能不足, 缺项取默认)
        FcpVectorStyle st;
        if (f.size() > 0) st.size = std::clamp((float)std::atof(f[0].c_str()), 0.f, 100.f);
        if (f.size() > 1) st.hardness = std::clamp((float)std::atof(f[1].c_str()), 0.f, 1.f);
        if (f.size() > 2) st.opacity = std::clamp((float)std::atof(f[2].c_str()), 0.f, 1.f);
        if (f.size() > 3) st.shape = std::clamp(std::atoi(f[3].c_str()), 0, 3);
        if (f.size() > 4) st.fill = std::atoi(f[4].c_str()) != 0 ? 1 : 0;
        if (f.size() > 5) parseRGBA(f[5], st.line);
        if (f.size() > 6) parseRGBA(f[6], st.c1);
        if (f.size() > 7) parseRGBA(f[7], st.c2);
        if (f.size() > 8) {
            size_t pp = 0, i = 0;
            while (i < 4 && pp <= f[8].size()) {
                auto cp = f[8].find(',', pp);
                std::string tok = (cp == std::string::npos) ? f[8].substr(pp) : f[8].substr(pp, cp - pp);
                st.p[i++] = (float)std::atof(tok.c_str());
                if (cp == std::string::npos) break;
                pp = cp + 1;
            }
        }
        if (f.size() > 9) st.mode = std::clamp(std::atoi(f[9].c_str()), 0, 2);   // (#2858) 渐变模式
        if (f.size() > 10) st.prSz = std::atoi(f[10].c_str()) != 0 ? 1 : 0;      // (#14519) 压感半径
        if (f.size() > 11) st.prOp = std::atoi(f[11].c_str()) != 0 ? 1 : 0;      // (#14519) 压感不透明度
        parseSvgBypass(f, st);   // (#3037 #15372) SVG语义旁路(段12+, 缺段=svg=0无旁路)
        out.push_back(st);
        if (pipe == std::string::npos) break;
        pos = pipe + 1;
    }
}

std::string formatFccVStyle(const FcpVectorStyle& st) {
    char buf[176];
    snprintf(buf, sizeof buf, "%.4f;%.4f;%.4f;%d;%d;%d,%d,%d,%d;%d,%d,%d,%d;%d,%d,%d,%d;%.4f,%.4f,%.4f,%.4f;%d;%d;%d",
             st.size, st.hardness, st.opacity, st.shape, st.fill ? 1 : 0,
             st.line[0], st.line[1], st.line[2], st.line[3],
             st.c1[0], st.c1[1], st.c1[2], st.c1[3],
             st.c2[0], st.c2[1], st.c2[2], st.c2[3],
             st.p[0], st.p[1], st.p[2], st.p[3],
             st.mode, st.prSz, st.prOp);
    std::string s(buf);
    if (!st.svg) return s;   // 段0-11 = 主模型(fcc自绘曲线语义不变)
    // SVG旁路固定段12-25(#3037): 全字段无条件dump(未用=默认), 解析侧免边界试探
    char seg[512];
    snprintf(seg, sizeof seg, ";%d;%d;%d;%d;%d;%d;%.4f;%.4f;%d;",
             1 | (st.sibling ? 2 : 0), st.fillRule, st.cap, st.join, st.paintOrder, st.spread,
             st.miter, st.dashOff < 0.f ? 0.f : st.dashOff, st.dashCount);
    s += seg;
    for (int i = 0; i < 8; i++) { snprintf(seg, sizeof seg, i ? ",%.4f" : "%.4f", st.dash[i]); s += seg; }
    s += ";";
    snprintf(seg, sizeof seg, "%d", st.nstops); s += seg;
    for (int i = 0; i < st.nstops && i < FcpVectorStyle::kMaxStops; i++) {
        snprintf(seg, sizeof seg, ",%.4f", st.stopPos[i]); s += seg;
    }
    for (int i = 0; i < st.nstops && i < FcpVectorStyle::kMaxStops; i++) {
        snprintf(seg, sizeof seg, ",%d,%d,%d,%d", st.stopCol[i*4], st.stopCol[i*4+1],
                 st.stopCol[i*4+2], st.stopCol[i*4+3]); s += seg;
    }
    s += ";";
    snprintf(seg, sizeof seg, "%d", st.snstops); s += seg;
    for (int i = 0; i < st.snstops && i < FcpVectorStyle::kMaxStops; i++) {
        snprintf(seg, sizeof seg, ",%.4f", st.sstopPos[i]); s += seg;
    }
    for (int i = 0; i < st.snstops && i < FcpVectorStyle::kMaxStops; i++) {
        snprintf(seg, sizeof seg, ",%d,%d,%d,%d", st.sstopCol[i*4], st.sstopCol[i*4+1],
                 st.sstopCol[i*4+2], st.sstopCol[i*4+3]); s += seg;
    }
    bool hasFx = st.fx > -1e29f;
    snprintf(seg, sizeof seg, ";%d,%.4f,%.4f", hasFx ? 1 : 0,
             hasFx ? st.fx + 8.f : 0.f, hasFx ? st.fy + 8.f : 0.f);
    s += seg;
    snprintf(seg, sizeof seg, ";%d,%.4f,%.4f,%.4f,%.4f", st.smode,
             st.sgx[0], st.sgx[1], st.sgx[2], st.sgx[3]);
    s += seg;
    // (#3182④) 段26: 辉光σ(feGaussianBlur stdDeviation; 0=无; 旧档缺段=默认0兼容)
    snprintf(seg, sizeof seg, ";%.4f", st.glowSigma);
    s += seg;
    // (#3182①) 段27/28: 毛绒位移振幅/频率(feTurbulence+feDisplacementMap; 0=无)
    snprintf(seg, sizeof seg, ";%.4f;%.4f", st.furScale, st.furFreq);
    s += seg;
    // (#3196) 段29: feTurbulence numOctaves(频谱层数; 旧档缺段=默认2兼容)
    snprintf(seg, sizeof seg, ";%d", st.furOct);
    s += seg;
    // (#3199) 段30: feDropShadow(sigma;dx+8;dy+8;r,g,b,a;group) — dx/dy+8偏移
    // 编码带符号(token转义'-'→','与负号冲突, 沿用段24 fx/fy先例); 0=无投影
    // (#3208根修) 编解码格式不匹配: 旧format用';'分隔把段30写成5个独立段
    // (sigma/dx/dy/col/group各占一段), parse端splitComma(f[30])只取到sigma单段
    // → dx/dy/col/group解码全废(shadowGroup恒0=renderShadowLayerGpu从不执行
    // =动画GPU路径feDropShadow整体缺失根因; 静态路径不经token直拷SvgVecCurve
    // 故#3199自测有阴影=假阳性)。对齐parse端契约: 单';'段内逗号分隔8元素。
    bool hasShadow = st.shadowSigma > 0.01f && st.shadowGroup > 0;
    {   // (#3208取证) 编码端shadowCol值定位(col alpha丢失链)
        static bool s_dumpF = false;
        if (!s_dumpF && hasShadow) {
            s_dumpF = true;
            fprintf(stderr, "[shadowdbg] fmt sig=%.2f dx=%.1f dy=%.1f col=%d,%d,%d,%d grp=%d\n",
                    st.shadowSigma, st.shadowDx, st.shadowDy, st.shadowCol[0],
                    st.shadowCol[1], st.shadowCol[2], st.shadowCol[3], st.shadowGroup);
        }
    }
    snprintf(seg, sizeof seg, ";%.4f,%.4f,%.4f,%d,%d,%d,%d,%d",
             hasShadow ? st.shadowSigma : 0.f,
             hasShadow ? st.shadowDx + 8.f : 8.f,
             hasShadow ? st.shadowDy + 8.f : 8.f,
             hasShadow ? st.shadowCol[0] : 0, hasShadow ? st.shadowCol[1] : 0,
             hasShadow ? st.shadowCol[2] : 0, hasShadow ? st.shadowCol[3] : 0,
             hasShadow ? st.shadowGroup : 0);
    s += seg;
    // (#3199) 段31: feTurbulence seed(SVG规范缺省0; 旧档缺段=0兼容)
    snprintf(seg, sizeof seg, ";%d", st.furSeed);
    s += seg;
    return s;
}

// A2(#2859): 样式token — formatFccVStyle转义(';'→'_'、','→'-'，字段均为
// 非负数无歧义)后前缀S。无逗号无分号 → 旧版曲线解析器视作非点token跳过。
std::string encodeVStyleToken(const FcpVectorStyle& st) {
    std::string s = formatFccVStyle(st);
    for (auto& c : s) {
        if (c == ';') c = '_';
        else if (c == ',') c = '-';
    }
    return "S" + s;
}

bool decodeVStyleToken(const std::string& tok, FcpVectorStyle& out) {
    if (tok.size() < 2 || tok[0] != 'S') return false;
    std::string s = tok.substr(1);
    for (auto& c : s) {
        if (c == '_') c = ';';
        else if (c == '-') c = ',';
    }
    std::vector<FcpVectorStyle> v;
    parseFccVStyleAttr(s, v);   // 单条无'|'分隔
    if (v.size() != 1) return false;
    out = v[0];
    return true;
}

// (#3037 #15372) SVG原始元素旁路token — 'D'前缀+百分号编码(仅保留/空白字符:
// ';'→%3B '|'→%7C '%'→%25 CR→%0D LF→%0A)。无逗号 → 与S token同口径,
// 本解析器与旧版一致视作非点跳过。存<path d>/<rect>等元素原文,
// 导出(未编辑)无损还原=SVG对等转换的往返保真通道。
// (#3043) 补XML属性安全转义: '"'→%22 '&'→%26 '<'→%3C '>'→%3E — D/T token
// 内嵌原文含引号/尖括号, 直接进stack.xml的fcc_curves="..."属性违反XML属性
// 语法(属性值在首个内嵌引号处截断; 朴素层标签扫描亦被'>'提前终止), .fcc
// 保存→重开仅还原首曲线(A4/动画T载荷同损)。decode侧通用%XX解码已兼容对称。
// (#3043) 补逗号转义 ','→%2C: parseFccCurvesAttr对';'分段先判逗号→当锚点,
// D token含path d="M20,220"类逗号被误析为垃圾锚(0,px)+srcXml丢失; T token
// 的extractAnimToken亦要求无逗号。token无逗号化与S token(','→'-')同设计。
std::string encodeSvgSrcToken(const std::string& xml, char prefix) {
    std::string out; out += prefix;
    for (char c : xml) {
        switch (c) {
        case ';': out += "%3B"; break;
        case '|': out += "%7C"; break;
        case '%': out += "%25"; break;
        case '\r': out += "%0D"; break;
        case '\n': out += "%0A"; break;
        case '"': out += "%22"; break;   // XML属性定界符
        case '&': out += "%26"; break;   // XML实体起始
        case '<': out += "%3C"; break;   // 标签起始(防层标签朴素扫描提前终止)
        case '>': out += "%3E"; break;   // 同上
        case ',': out += "%2C"; break;   // 锚点解析歧义(path d="x,y"逗号)
        default:  out += c;     break;
        }
    }
    return out;
}
static int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
bool decodeSvgSrcToken(const std::string& tok, std::string& outXml) {
    if (tok.size() < 2 || (tok[0] != 'D' && tok[0] != 'T' && tok[0] != 'J')) return false;   // D=元素原文 T=文档级动画 J=内嵌JS载荷(#3363)
    std::string s;
    s.reserve(tok.size());
    for (size_t i = 1; i < tok.size(); i++) {
        if (tok[i] == '%' && i + 2 < tok.size()) {
            int hi = hexVal(tok[i + 1]), lo = hexVal(tok[i + 2]);
            if (hi >= 0 && lo >= 0) { s += (char)(hi * 16 + lo); i += 2; continue; }
        }
        s += tok[i];
    }
    outXml = std::move(s);
    return true;
}

// (#2778) 解析fcc_curves锚点串 — 编辑器加载与看图侧渲染共用的统一解析器
// (原editor.cpp加载路径内联解析提取为公共实现, 保证两模式口径一致)
void parseFccCurvesAttr(const std::string& curvesStr,
                        std::vector<std::vector<std::pair<float,float>>>& outAnchors,
                        std::vector<char>& outIsRect,
                        std::vector<char>& outIsInverted,
                        std::vector<char>* outIsOpen,
                        std::vector<std::string>* outStyleToks,
                        std::vector<std::vector<float>>* outPressure,
                        std::vector<std::string>* outSvgSrc) {
    outAnchors.clear(); outIsRect.clear(); outIsInverted.clear();
    if (outIsOpen) outIsOpen->clear();
    if (outStyleToks) outStyleToks->clear();
    if (outPressure) outPressure->clear();
    if (outSvgSrc) outSvgSrc->clear();
    // 格式: [R:][I:][O:]x1,y1;x2,y2;...|x3,y3;... (R=矩形, I=反相, O=非闭合#2820)
    // A2(#2859): 每条曲线可尾随样式token ";S..."(无逗号→本解析器与旧版
    // 一致地视作非点token跳过, 不影响锚点提取; 命中S前缀则捕获供调用方解码)
    // (#14519) 锚点可带第3值=压力 "x,y,p"(压感笔/喷枪叠加): 旧版解析器atof
    // 读x后从首逗号+1读y, 第3值天然被忽略 → 零兼容破坏; 无第3值=满压1
    size_t cpos = 0;
    while (cpos < curvesStr.size()) {
        auto pipePos = curvesStr.find('|', cpos);
        std::string oneCurve = (pipePos == std::string::npos) ?
            curvesStr.substr(cpos) : curvesStr.substr(cpos, pipePos - cpos);
        bool isRectCurve = false;
        bool isInvertedCurve = false;
        bool isOpenCurve = false;   // (#2820/#13997) O:前缀=非闭合曲线
        while (oneCurve.size() >= 2 && oneCurve[1] == ':' &&
               (oneCurve[0] == 'R' || oneCurve[0] == 'I' || oneCurve[0] == 'O')) {
            if (oneCurve[0] == 'R') isRectCurve = true;
            if (oneCurve[0] == 'I') isInvertedCurve = true;
            if (oneCurve[0] == 'O') isOpenCurve = true;
            oneCurve = oneCurve.substr(2);
        }
        std::vector<std::pair<float,float>> pts;
        std::vector<float> press;   // (#14519) 每锚点压力(缺省1)
        std::string styleTok;   // A2: 该曲线的尾随样式token(""=无)
        std::string svgSrcTok;  // (#3037) D: SVG原始元素旁路token(""=无)
        size_t ppos = 0;
        while (ppos < oneCurve.size()) {
            auto semiPos = oneCurve.find(';', ppos);
            std::string ptStr = (semiPos == std::string::npos) ?
                oneCurve.substr(ppos) : oneCurve.substr(ppos, semiPos - ppos);
            // (#3043) token前缀判定先于逗号/锚点分支: D/T token内path d="x,y"
            // 类逗号曾被误析为锚点(垃圾值0,px且srcXml丢失)。锚点串恒以数字/
            // 符号起始, 不与S/D/T前缀冲突; T=文档级动画载荷(extractAnimToken
            // 单独提取), 此处透明跳过不进锚点也不进svgSrc。
            if (!ptStr.empty() && ptStr[0] == 'S' && styleTok.empty()) {
                styleTok = ptStr;   // A2: 无逗号+S前缀=样式token(首个)
            } else if (!ptStr.empty() && ptStr[0] == 'D' && svgSrcTok.empty()) {
                svgSrcTok = ptStr;  // (#3037) D前缀=SVG原始元素旁路(首个)
            } else if (!ptStr.empty() && ptStr[0] == 'T') {
                // 文档级动画token: 跳过(防逗号误锚点)
            } else {
                auto commaPos = ptStr.find(',');
                if (commaPos != std::string::npos) {
                    float px = (float)std::atof(ptStr.c_str());
                    float py = (float)std::atof(ptStr.c_str() + commaPos + 1);
                    pts.push_back({px, py});
                    float p = 1.f;
                    auto comma2 = ptStr.find(',', commaPos + 1);
                    if (comma2 != std::string::npos)
                        p = (float)std::atof(ptStr.c_str() + comma2 + 1);
                    press.push_back(p);
                }
            }
            if (semiPos == std::string::npos) break;
            ppos = semiPos + 1;
        }
        // (#2820) 非闭合曲线2锚点即成立(闭合需≥3)
        if (pts.size() >= (isOpenCurve ? size_t(2) : size_t(3))) {
            outAnchors.push_back(std::move(pts));
            outIsRect.push_back(isRectCurve ? 1 : 0);
            outIsInverted.push_back(isInvertedCurve ? 1 : 0);
            if (outIsOpen) outIsOpen->push_back(isOpenCurve ? 1 : 0);
            if (outStyleToks) outStyleToks->push_back(std::move(styleTok));
            if (outPressure) outPressure->push_back(std::move(press));
            if (outSvgSrc) outSvgSrc->push_back(std::move(svgSrcTok));
        }
        if (pipePos == std::string::npos) break;
        cpos = pipePos + 1;
    }
}

} // namespace fcp
