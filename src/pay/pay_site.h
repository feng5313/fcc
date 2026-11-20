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

// 站点汇总（更新检查合并拉取：一次请求同时返回已支付订单数+成功分享数）
struct SiteSummary {
    bool ok = false;         // 服务器已应答（快照有效）
    int64_t orders = 0;      // 已支付订单个数
    int64_t shares = 0;      // 成功分享次数（本机作为分享者）
};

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
