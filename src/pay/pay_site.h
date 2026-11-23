// =====================================================================================
// pay_site.h — fcc.zyfun.com 站点 API 客户端（订单上传/查询 v1，事务#2625）
// =====================================================================================
// 定位：
//   * 纯后台设施（无 UI、无 i18n 文案）：落账后尽力上传 + 按需查询。
//   * 设备标识 = SHA256( lower(账户名 utf8) "|" hex(硬件指纹16B) ) → 64 小写 hex，
//     与服务端约定的 opaque id 一致（服务端不解读内容，仅作配额/索引键）。
//   * 流量控制（风主令）：上传/查询 单机各 2 次/日 —— 本地注册表计数先行拦截，
//     服务端 PostgreSQL 原子配额为权威兜底（双重防线）。
//   * 传输复用 net::（WinHTTP 同步阻塞）—— 仅 worker 线程调用，渲染线程禁用！
//   * 明文薄壳：无凭据、无敏感逻辑，不参与 seal 加密清单。
// =====================================================================================
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace pay {
namespace site {

struct UploadResult {
    bool ok = false;          // 请求到达服务器且响应可解析
    bool quotaHit = false;    // 当日上传配额耗尽（本地计数或服务器 429）
    int accepted = 0;         // 本次调用新接受订单数
    int64_t total = 0;        // 服务器侧该设备订单总数
};

struct QueryResult {
    bool ok = false;
    bool quotaHit = false;    // 当日查询配额耗尽
    int64_t count = 0;        // 成功支付订单个数
    std::vector<int64_t> paidAt;  // 支付时间（unix 秒，升序，最多 100 条）
};

// 设备标识（64 小写 hex；账本同机同账户恒定）
std::string deviceId();

// 上传账本中全部已结算(status==1)订单（服务器按 id+单号幂等去重；超 32 单取最近 32）
// worker 线程调用
UploadResult uploadSettled();

// 查询成功支付订单个数与支付时间。worker 线程调用
QueryResult queryOrders();

// 官网访问 URL: https://fcc.zyfun.com/?v=<令牌>。令牌 = AES-GCM 加密的
// **单向散列设备标识**(deviceId, 即 SHA-256(账户名|硬件指纹) 散列)——
// 不含硬件信息/账户名原文, 无隐私可泄露。站点解密后按设备识别访问来源
// （风主令 #12400）。UI 线程可用（无网络调用）。
std::string visitUrl();

// ---- 安装/活跃遥测（#12413 风主令：服务器统计安装率/成功率/7日活跃/月活跃） ----
// event: "install"(安装时, 安装器埋点) / "install_ok"(安装成功, 安装器埋点) /
//        "active"(活跃, 正常启动埋点: 安装起前 7 日每日 ≤1 次, 之后每月 ≤1 次)。
// 幂等（宁错过不多发）: 注册表标记(tele_* 值) + 服务端 PK(id,event,day) 双层。
// ver/lang 由调用方传入（pay_site 不依赖主程序版本/i18n 符号, 保持可独立单测）;
// lang 可为 nullptr（安装器早期 i18n 未就绪时）。返回 true=服务器已接收。
bool telemetrySend(const char* event, const char* ver, const char* lang);

// telemetryActive — 启动时调用（worker/任意线程; 内部按周期规则决定是否发送）。
// 发送失败也记"今日已尝试"，当日不再重试（宁错过不多发）。
bool telemetryActive(const char* ver, const char* lang);

// telemetryActiveAsync — 同 telemetryActive 但 detach 线程执行（风主令: 严禁
// 拖慢主界面体验——注册表检查+10s 网络超时全部离开调用线程）。启动埋点用。
void telemetryActiveAsync(const char* ver, const char* lang);

// telemetrySendAsync — detach 线程发送 install/install_ok（安装器埋点用,
// 不阻塞安装主线程; active 请用 telemetryActive）。
void telemetrySendAsync(const char* event, const char* ver, const char* lang);

// 落账成功后的后台尽力上传（每日限额内；失败静默不重试轰炸；异步，立即返回）
void notifySettledAsync();

// ---- 分享程序（#2800 风主令：制作嵌入/安装上报/汇总查询；URL 零 ident 明文） ----

// 站点汇总（更新检查合并拉取：一次请求同时返回已支付订单数+成功分享数；
// #13745 扩展：40 位用户 uid + 未消耗愿望星数 + 愿望树增量同步）
struct SiteSummary {
    bool ok = false;         // 服务器已应答（快照有效）
    int64_t orders = 0;      // 已支付订单个数
    int64_t shares = 0;      // 成功分享次数（本机作为分享者）
    int64_t uid = 0;         // 服务器分配的唯一 40 位用户 ID
    int64_t stars = 0;       // 未消耗愿望星数（≥5 → 暂停计费，附加条件）
};

// ---- 愿望树 + 愿望星（#13745 风主令：用户改进意见系统） ----
// 星 ID = uid(40) | 用户星序号(16) | 用途(8: 0未使用/1发布/2支持/3否定)
// 愿望 ID = uid(40) | 用户愿望序号(16) | 0
// 同步：更新检查合并拉取（fetchSummary，日配额 w=20）携带增量（按时间差异）+ 排名前 30
//       分支；"显示更多"另发 GET /api/v1/wish?rank=<rankEnd> 拉取后继 30 个分支（周限
//       mw=10，超限后服务端屏蔽该 IP 一周）。愿望动作 POST 不限次数（每次仅消耗一颗星）。
enum WishAction {
    WishPublish = 0,   // 根分支发布全新愿望（消耗 1 星，新愿望拥有 1 星）
    WishSplit = 1,     // 在某愿望下发布分支愿望（消耗 1 星，初始 1 星）
    WishSupport = 2,   // 支持：该愿望 +1 星（消耗 1 星）
    WishNegate = 3,    // 否定：该愿望 -1 星（消耗 1 星；分支星总数归零自动删除）
};
enum WishResult {
    WishOK = 0,
    WishBusy = 1,       // 已有愿望请求在途（UI 应等上次完成）
    WishNoStar = 2,     // 没有未消耗的愿望星
    WishNotFound = 3,   // 目标愿望不存在或已被删除
    WishQuota = 4,      // 服务端限流应答（429：日拉取配额、"更多"周限或 IP 封禁）
    WishRejected = 5,   // 大模型审查不适合 → 拒绝发布并返还星
    WishTooDeep = 6,    // 分拆超过分支层深上限
    WishBadText = 7,    // 文本为空/无效
    WishTransport = 8,  // 传输或应答异常（服务端 5xx/解析失败）
    WishQueued = 9,     // 大模型不可用 → 服务端暂存待审（恢复后自动审核发布/返还）
};

// WishPr — 关联 PR（一条愿望可多个，13:25 风主令；进度高在前）
struct WishPr {
    int num = 0;         // PR 号（UI 序号链接）
    int st = 0;          // 进展：0讨论中 1评估中 2已否定 3开发中
    int pg = -1;         // 进度%（-1=无）
    std::string url;     // PR 链接
};

struct WishNode {
    int64_t id = 0;
    int64_t parent = 0;      // 0 = 根分支
    int own = 0;             // 该愿望拥有的星数（否定可为负）
    int branch = 0;          // 分支内愿望星总数（含后代，服务端维护）
    std::string text;        // UTF-8，≤2048 字节（服务端截断复查）
    std::string en;          // 大模型英文翻译（审查同请求产出；空或==text 不对照显示）
    std::string title;       // 长愿望(>128字节)服务端大模型生成的列表短标题（空=短愿望直接显示原文 #2810）
    int status = 0;          // 进展：0讨论中 1评估中 2已否定 3开发中（多PR取进度最高者）
    int progress = -1;       // 开发进度%（-1=无，不显示）
    int sup = 0;             // 支持动作数（星数 hover 提示用 #13827）
    int neg = 0;             // 反对动作数（星数 hover 提示用 #13827）
    std::string prUrl;       // 多PR编码串 "num,st,pg,url|..."（服务端聚合；prs 为解析态）
    std::vector<WishPr> prs; // 关联 PR 列表（进度降序；运行期由 prUrl 解析，不持久化）
    int64_t at = 0;          // 服务器更新时间（unix 秒）
    bool inWindow = false;   // 属于已拉取的排名窗口（UI 只渲染这些根分支）
};

struct WishSnapshot {
    bool ok = false;              // 至少一次同步成功
    int64_t uid = 0;
    int stars = 0;                // 未消耗愿望星数
    int starShare = -1;           // 未消耗分享星数（#14101 来源标记，-1=尚未同步）
    int starPay = -1;             // 未消耗付费星数（#14101 来源标记，-1=尚未同步）
    int starSpent = -1;           // 已消耗星数含没收（#14101 来源标记，-1=尚未同步）
    std::vector<WishNode> nodes;  // 已知节点（含窗口外的最近变更行；UI 按 inWindow 渲染）
    bool more = false;            // 服务器仍有未拉取分支（显示更多）
    int rankEnd = 0;              // 已拉取到的排名位置（显示更多请求起点）
    int64_t syncAt = 0;           // 增量同步游标（服务器时间；dmore 时保留旧值）
    bool busy = false;            // 同步/动作在途（UI 禁用按钮）
    WishResult lastCode = WishOK; // 最近一次动作结果（UI 反馈文案）
    std::string lastNotice;       // 最近一次动作服务端 notice 文案（#13958：反对垃圾返还/审查
                                  // 拒绝返还上限；非空时 UI 就地文字展示，空=维持 lastCode 文案）
    int64_t lastWishId = 0;       // 最近一次新愿望 ID
};

inline constexpr size_t kWishTextMaxBytes = 2048;

// 快照（线程安全，无网络；UI 线程可用）
WishSnapshot wishSnapshot();

// 就地截断 UTF-8 文本到 2048 字节（字符边界安全），返回删去的字节数
size_t wishTruncateUtf8(std::string& text);

// 愿望动作（worker/后台线程同步阻塞：发布/分拆需等审查，超时 12s）
WishResult wishPerform(WishAction action, int64_t wishId, const std::string& text);
void wishPerformAsync(WishAction action, int64_t wishId, std::string text);  // detach（UI 入口）

// 显示更多：拉取后继排名 30 个分支（本地周限 mw<10 门控；服务端权威周限 10/周）
bool wishPullMore();
void wishPullMoreAsync();

// "显示更多"是否可用（本地周计数 <10，只读无副作用；UI 门控用）
bool wishMoreAllowed();

// 分享者嵌入令牌 = AES-256-GCM(VISIT_KEY) 可逆加密 "<deviceId>|fccweb-share-v1"
// （base64url，与访问令牌同密钥同风格）。制作分享程序时嵌入尾部 manifest —— 禁
// ident 明文。UI/任意线程可用（无网络调用）。
std::string shareEmbedToken();

// 分享安装上报（安装器 install_ok 埋点调用）：embedToken=尾部 manifest 携带的
// 分享者令牌；内部解密验真 → 生成报告令牌 "<sharer>|<installer>|fccweb-share-v1"
// → POST /api/v1/share（X-Visit-Token=安装者本人；服务端核对令牌安装者一致 +
// 安装者全局唯一终身一次防刷）。注册表 once 标记（成功/dup 后终身不再发）。
// worker 线程调用（网络 3s 超时）。
bool shareReport(const char* embedToken);
void shareReportAsync(const char* embedToken);   // detach 尽力（不阻塞安装收尾）

// 汇总查询（更新检查同时触发，#2800）：GET /api/v1/summary 仅带访问令牌头（URL
// 无 ident）。本地 q 配额 2/日与订单查询共享；服务端权威兜底。worker 线程。
bool fetchSummary();
void fetchSummaryAsync();           // detach（更新检查触发）
SiteSummary lastSummary();          // 线程安全快照（UI 读）

// ---- 传输抽象（生产=net:: WinHTTP 同步；PAY_TESTS 可注入桩） ----
struct HttpRequest {
    std::string url;
    std::string method;   // "GET"/"POST"
    std::string body;
    std::string contentType;
    std::string visitToken;   // X-Visit-Token 头（站点识别访问来源, #12400）
    uint32_t timeoutMs = 0;   // 0=默认(订单 10s)；遥测传 3s(风主令: 活跃/订单分别限 3s/10s)
};
using HttpFn = int (*)(const HttpRequest&, std::string& respBody);  // 返回 HTTP 状态码；0=传输失败

#ifdef PAY_TESTS
// ---- 测试钩子（交付版不含） ----
void setHttpForTest(HttpFn fn);              // 注入传输实现（nullptr=恢复桩）
void setRegKeyForTest(const wchar_t* path);  // 配额注册表键（空=恢复默认）
void setBaseForTest(const char* url);        // API base URL（空=恢复默认）
void resetQuotaForTest();                    // 清空本地当日配额计数
// 订单防伪签名（#12402 规范锚定：与 uploadSettled 上传路径同一实现）
std::string orderSigForTest(const char* no, int ch, int64_t amt, int64_t at,
                            const char* txn);
#endif

}  // namespace site
}  // namespace pay
