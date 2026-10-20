#pragma once

#include <cstdint>
#include <string>

struct ImDrawList;

namespace pay {

void renderAboutPaySection();
void renderBadgeAndDialogs(const ImDrawList*, float w, float h);

// Ok=支付确认成功(落账)；Timeout/Fail=通道真实故障；Pending=已就绪等待事件；
// Unknown=按钮检测一次但无法确认（无事件/查无交易，留在页面）
enum class TransferOutcome : int { Ok = 0, Timeout, Fail, Pending, Unknown };
enum class PayPlan : int { Year = 0 };  // 单一计费模式：仅年度付费

struct ChannelRequest {
    int kind;
    int plan;
    uint64_t amountCents;
};

// 事件驱动通道 API（作者 #10811：Working 页未点按钮不自动轮询/无脑重试）：
//   start     = 通道准备一次（alipay=precreate 出码；paypal=开浏览器+回环监听）
//   check     = 单次真实检测（仅按钮点击/事件触发；alipay=trade.query；
//               paypal=已捕获回跳 tx 才 PDT 验真，无事件诚实 Unknown）
//   pollEvent = 非阻塞被动事件探测（paypal 回跳；无事件 Pending）
//   stop      = 结束会话（释放回环监听/清理）
struct ChannelApi {
    TransferOutcome (*start)(const ChannelRequest&) = nullptr;
    TransferOutcome (*check)(const ChannelRequest&) = nullptr;
    TransferOutcome (*pollEvent)(const ChannelRequest&) = nullptr;
    void (*stop)(void) = nullptr;
};

void setChannelApi(const ChannelApi& api);
void setChannelCancelHook(void (*fn)());

// 通道自动决策（风主钦定）：地址为中国大陆 且 界面语言=简体中文 → 0=支付宝
// （人民币区）；其余一律 1=PayPal（美元区）。无通道选择页
int defaultChannelKind();
const char* currencySymbolFor(int kind);
std::string formatCents(uint64_t cents);
void splitUsedDays(uint64_t days, int& y, int& m, int& d);
std::string ftToDateStr(uint64_t fileTime);

uint64_t planAmountCents(int plan);
bool planAvailable(int plan);

const char* uiStateStr();
bool payDialogActive();

void payDlgOpen();             // 打开即确认页（通道已自动决策）
void payDlgStartTransfer();
void payDlgCheckClicked();    // Working 页「我已完成支付」→ 真实检测一次
void payDlgCancelClicked();   // Working 页「取消支付」→ 检测一次，未付则关闭
bool payDlgBusy();
TransferOutcome payDlgPumpOnce();
void payDlgClose();

#ifdef PAY_TESTS
void setDefaultChannelForTest(int kind);
void setChannelApiForTest(const ChannelApi& api);
int payDlgStageForTest();
bool payDlgLastCheckUnknownForTest();   // 上次检测是否"无法确认"（UI 提示用）
#endif

}
