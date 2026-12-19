#pragma once
// ============================================================================
// compat.h — P7 版本兼容管理（docs/data-compatibility-refine.md §8 / R9）
//
// 明文白名单模块：纯迁移框架，无任何金额/资格语义。
// 目标：旧版本数据/格式/脚本在新版 fcc 上无缝加载；未知字段永不丢失；
//       向前（更新版本写出的）文件明确只读降级。
//
// 版本常量（单一定义点，全部 inline constexpr 可被多目标免链接引用）：
//   kConfigVersion   — fcc.json 顶层 config_version（v0=无字段的历史文件；
//                      v1=引入 config_version 字段本身 + update 节默认值；
//                      v2=update.auto_enabled 迁移为静默后台自动更新默认开 #3550）
//   kImageMetaVersion— .fcc.json（sidecar / JPEG APP2 / PNG tEXt / FCP
//                      metadata.json 内嵌同构）meta_version（v0=无字段）
//   kFcpFormatVersion— FCP 容器（stack.xml 根元素 fcc_version 属性 /
//                      metadata.json format_version 字段；无版本=按 v1 处理）
//   kLuaApiVersion   — Lua 宿主 API 版本（Env: app.luaApiVersion；
//                      脚本头 `-- fcc-api: >=N [<=M]` 声明）
//
// 注意：fcc.json 内 airwave/sway 的局部 "version" 键是各自领域的独立
// 版本语义（如 airwave v3=删除 climax_mult 新增 base_force 的默认值迁移），
// **不属于**全局 config_version 迁移链，kSteps 永不触碰这两个键。
// ============================================================================
#include <cstddef>
#include <nlohmann/json.hpp>

namespace compat {

// ---- 版本常量 -------------------------------------------------------------
inline constexpr int kConfigVersion = 2;
inline constexpr int kImageMetaVersion = 1;
// FCP 容器格式版本: v1=基线; v2(#3038)=加密体系特性(security.bin 安全头 +
// FCE1 加密条目负载 + <layer fcc_enc> 属性)。写入端按是否启用加密取有效值。
inline constexpr int kFcpFormatVersion = 1;
inline constexpr int kFcpFormatVersionEnc = 2;
// FCP 用户元数据清单 metadata/manifest.json 的 "version" 字段
// (条目结构变化时递增; 读端高于此值→告警跳过条目解析, 数据原样留在ZIP内)
inline constexpr int kFcpManifestVersion = 1;
// v2: fcc.events事件总线 / fcc.rpc_register扩展RPC域 /
//             fcc.register_run+run(--run入口) / xgl自注册渲染管线 /
//             audio域 / particle spawn_batch·kill_tagged·bio_grid_info
inline constexpr int kLuaApiVersion = 3;

// ---- 迁移步骤与链 ----------------------------------------------------------
// 迁移函数铁律（docs/data-compatibility-refine.md §8「迁移步骤编写规范」）：
//   1. 不得删除无法识别的键/字段（只增/改/留 — 保证旧版 fcc 可回滚读取）；
//   2. 幂等：对同版本重复执行结果一致；
//   3. 返回 false = 本步失败 → migrate 整体失败并保留原 json（不写回损坏数据）。
struct Step {
    int from;
    int to;
    bool (*fn)(nlohmann::json&);
};

// fcc.json config_version 迁移链（单调递增；追加步骤见 §4.7 规范）
const Step* kSteps();
size_t kStepCount();

// .fcc.json meta_version 迁移链（当前为空：v1 仅引入 meta_version 字段本身，
// 由 migrateImageMeta 落章；未来 meta 结构变更在此追加）
const Step* kMetaSteps();
size_t kMetaStepCount();

// 泛型迁移执行器（公开供单测注入自定义链验证失败回滚语义）：
// 从 fromVer 起沿链逐级执行；返回最终版本；<0 = 错误（json 原样保留）。
// 错误码：-1=fromVer 非法（负数）；-2=链断裂（fromVer 无后续步骤但低于链尾，
// 说明注册表被破坏）；-3=步骤执行失败（已还原）。
int migrateWithChain(nlohmann::json& j, int fromVer, const Step* steps, size_t count);

// fcc.json 入口：读取顶层 config_version（缺失/类型非法/负数 → 容错按 0），
// 执行 kSteps 链，成功后落章 config_version=最终版本。返回最终版本（<0=失败）。
int migrateConfigJson(nlohmann::json& j);

// .fcc.json 元数据版本推断（meta_version 缺失=按已知键集特征推断 v0/v1）：
//   - 含合法数字 meta_version → 该值（负数/非数字容错按 0）
//   - 缺失：v1 的唯一键集特征即 meta_version 字段本身（当前 v1 无其他新增
//     键）→ 缺失一律推断 v0；未来 v1+ 若引入特征键，在实现处按键集升级推断。
int inferImageMetaVersion(const nlohmann::json& j);

// .fcc.json 入口：推断版本 → 执行 kMetaSteps 链 → 落章 meta_version。
// 返回最终版本（<0=失败，json 原样）。
int migrateImageMeta(nlohmann::json& j);

// ---- FCP 容器版本 ----------------------------------------------------------
// 解析 stack.xml 根元素 <image ... fcc_version="N"> 属性。
// 缺失/非数字/负数 → 按 v1 处理（历史文件无版本号，v1=引入该属性）。
int stackXmlFccVersion(const std::string& stackXml);

// 只读判定：文件版本高于当前宿主支持版本（未知更高版本 → 只读打开，
// 编辑器写功能禁用；docs/data-compatibility-refine.md §8）。
// 宿主支持上限 = kFcpFormatVersionEnc(#3038): v2加密文件本版可读写,
// 旧版宿主(上限1)对v2只读 → 防旧版把加密层当普通层破坏性重写。
inline bool fcpReadOnly(int fileVersion) { return fileVersion > kFcpFormatVersionEnc; }

// metadata.json 落章 format_version（FCP 容器格式版本，区别于 meta_version）：
// metaJson 为合法 JSON object → 增改 format_version=kFcpFormatVersion 输出到 out
// （其余键原样保留），返回 true；非 object（空串/损坏）→ out=原样，返回 false。
bool stampFcpMetadataFormatVersion(const std::string& metaJson, std::string& out);

// ---- (#3046) 图层 offset 偏移 stack.xml 属性编解码 ----------------------------
// fcc_offX/fcc_offY（像素单位，默认 0/0；与 x/y 摆放参数区分 — offset 是图层在
// 更大画布合成空间中的附加平移，用于多个不同 offset 图层拼接更大图）。
// 写读共用唯一实现（fcp_format.cpp 写路径 / parseFcp / 编辑器工程载入 /
// 帧元数据解析全部经此 → 属性名/格式/边界规则零分歧，单测直测往返）。
// 序列化 %.9g（float 十进制无损往返，同 fcc_scale_x 口径）；双 0 → 空串
// （属性省略 = 旧档字节级兼容）。
// 解析边界安全：前置空格 + key=" 精确匹配（防 "xffcc_offX" 子串误命中）。
std::string formatFccOffAttrs(float offX, float offY);
// 返回 true = 任一属性存在（缺失分量保持入参原值不动）；false = 双缺失。
bool parseFccOffAttrs(const std::string& layerTag, float& outX, float& outY);

// ---- Lua 脚本 API 版本声明 --------------------------------------------------
// 解析脚本头部注释 `-- fcc-api: >=N` 或 `-- fcc-api: >=N <=M`。
// 仅扫描脚本前 4KB 内、首个非注释非空行之前的行（头部注释区）。
// 未声明 → has=false（不限制）；声明中数字解析失败 → has=false（容错放行，
// 由宿主日志告警）。minVer=0 表示无下限，maxVer=0 表示无上限。
struct LuaApiDecl {
    bool has = false;
    bool malformed = false;  // 声明了 fcc-api 但格式无法解析
    int minVer = 0;
    int maxVer = 0;
};
LuaApiDecl parseLuaApiDecl(const std::string& scriptHead);
// 宿主版本是否满足声明
inline bool luaApiSatisfied(const LuaApiDecl& d, int hostVer) {
    if (!d.has) return true;
    return (d.minVer == 0 || hostVer >= d.minVer) &&
           (d.maxVer == 0 || hostVer <= d.maxVer);
}

// ---- 状态 -------------------------------------------------------------------
// 最近一次 migrateConfigJson 的结果（启动后 Env compat.configVersion 读；
// 原子，0=尚未执行迁移）
int lastConfigVersion();

} // namespace compat
