// ============================================================================
// ext_pay.h — 插件/扩展单独付费（不使用 fcc 主体付费通道）
// ----------------------------------------------------------------------------
// 原则（风主钦定）: 支付流程与收款完全由插件作者自己管理（fcc 不参与
// 收款、不验证授权）。fcc 仅提供三件事:
//   1. 付费声明清单 fcc_market.json 的解析与展示（价格/试用天数/付费入口）
//   2. 本机付费/试用状态的记录与查询（Windows 注册表, 带防手改校验）
//   3. 付费入口 UI（搜索结果[试用]按钮 / 列表[付费]按钮 / 插件自弹对话框）
//
// 清单 fcc_market.json（仓库根目录, 插件/扩展通用）:
//   {
//     "id":         "可选, 付费记录唯一ID(默认=仓库名)",
//     "name":       "可选, 显示名",
//     "paid":       true,
//     "price":      "¥12",
//     "trial_days": 30,          // 试用期天数(不足30按30保底)
//     "pay_url":    "https://...",   // 作者收款页(爱发电/收款码页/paypal.me等)
//     "pay_desc":   "付款说明(如何获取激活方式)"
//   }
//   落盘位置: 扩展=extensions/<pkg>/fcc_market.json(随包安装);
//             插件=安装时从 zip 提取写 plugins/<dll去扩展名>.market.json
//
// 记录存储: HKCU\Software\FlowSeeSee\ExtPay\<id>
//   "v" = JSON {"trial_start":<ft>,"trial_days":N,"paid":0|1,"paid_at":<ft>,"data":"..."}
//   "s" = 校验串 sha256(id|v|机器盐) — 手改 v/s/盐即失效, 按无记录处理
//   (重新计 30 天试用; 插件侧仍以自己的验证为准, fcc 记录仅驱动 UI 状态)
//
// 线程模型: 全部 API 线程安全(内部互斥); renderDialog 仅渲染线程调用。
// ============================================================================
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace extpay {

// ---- 付费声明 ----
struct Decl {
    bool paid = false;        // 是否收费
    std::string price;        // 价格展示串("¥12"; 可空)
    int trialDays = 30;       // 试用期天数(保底30)
    std::string payUrl;       // 付费页面URL(可空=插件自管)
    std::string payDesc;      // 付费说明(可空)
    std::string name;         // 显示名(可空=用id)
    std::string id;           // 清单自定义记账id(可空=调用方默认: 包名/仓库名)
};

// JSON → Decl（付费声明内容; 解析失败/非对象返回 false）
bool parseDecl(const std::string& json, Decl& out);

// 内存声明表（搜索结果/安装提取/插件 declare 写入; 磁盘清单加载兜底）
void setDecl(const std::string& id, const Decl& d);
bool getDecl(const std::string& id, Decl& out);
std::vector<std::string> declaredIds();  // 已登记 id 清单(稳定排序)

// 磁盘清单加载(exe 相对路径, '/'分隔; 找到→parse+setDecl 返回true)
bool loadDeclFile(const std::string& relPathUtf8);

// ---- 注册表记录 ----
struct Info {
    bool has = false;           // 有合法记录
    uint64_t trialStartFt = 0;  // 试用起点(Windows FILETIME)
    int trialDays = 0;
    bool paid = false;
    uint64_t paidAtFt = 0;
    std::string data;           // 插件自定义付费凭证
};

// 记录 id 白名单(防注册表路径滥用): 非空、≤128、无 '/' '\\' ".."、不以'.'开头
bool safeId(const std::string& id);

Info query(const std::string& id);
// 插件验证用户付费凭证后记录已付费（data=凭证串, ≤4096字节）; 返回是否成功
bool record(const std::string& id, const std::string& data);
// 开始试用（幂等: 已有合法记录不动; days<30 保底30）; 返回是否本次新建
bool beginTrial(const std::string& id, int days);

// 试用剩余整天数(向上取整; 无记录/已付费/未过期计算); 过期或无=0
int trialLeftDays(const Info& info);
bool trialExpired(const Info& info);   // 有记录 && !paid && 已过试用期末

// 当前系统 FILETIME（抽取便于测试）
uint64_t nowFileTime();

// ---- 付费对话框（任意线程请求; 渲染线程渲染） ----
void requestDialog(const std::string& id);   // 打开（id 非法=忽略）
bool dialogActive();
void renderDialog();                          // renderer 每帧调用

}  // namespace extpay
