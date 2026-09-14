// ============================================================================
// compat.cpp — P7 版本兼容管理实现（docs/pay.md §4.7 / R9）
//
// 纯逻辑：仅依赖 nlohmann/json 与标准库（无 log.cpp/Env 依赖），可同时编入
// fcc.exe、fcc_lua_plugin.dll 与单测 harness。调用方负责日志与 UI。
// ============================================================================
#include "compat.h"

#include <algorithm>
#include <atomic>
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
