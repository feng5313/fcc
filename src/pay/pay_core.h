#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

namespace pay {

struct OrderRec {
    char orderNo[40] = {};
    int channel = 0;
    uint64_t amountCents = 0;
    uint64_t createdFt = 0;
    int status = 0;
    char txn[32] = {};   // #2332 风主令：PayPal 回跳拿到的 tx 即刻落盘（重启后可直接 PDT 验真）
    int uploaded = 0;    // 已成功上报官网标记（内存态; 持久化=订单子键命名值 up, 不动 POR2 记录）
};

// 小写归一账户名（utf8；大小写改名不算换账户）。站点 API 设备标识与订单绑定共用
std::string accountNameUtf8();

bool orderRegister(const char* orderNo, int channel, uint64_t cents);
// #2332 风主令：tx 获取即刻落盘（先落盘再验真，防"验真成功后、写库前"崩溃窗口）
bool orderSetTxn(const char* orderNo, const char* txn);
bool orderMarkSettled(const char* orderNo);
bool orderMarkDetached(const char* orderNo);
// 官网上报标记（订单子键命名值 up=1; 上传成功后调用, 严格避免重复上传）
bool orderMarkUploaded(const char* orderNo);
size_t orderListPending(std::vector<OrderRec>& out);
size_t orderListAll(std::vector<OrderRec>& out);
bool orderSettleFromRestart(const char* orderNo);

// #11343 风主令：账本注册表 I/O 只在后台/工作线程做；渲染线程只读内存快照
void ledgerRefresh();
size_t ledgerSnapshot(std::vector<OrderRec>& out);

// #2332 风主令：当日（本机本地日期）已生成的支付订单数（任何状态均计入，读内存
// 快照零注册表 I/O）；UI 达上限(5)时禁止再生成并报错
int ordersTodayCount();

uint64_t pauseDaysRemaining();

// 计费状态显示优先级：0=永久停止 1=暂停剩余 2=限时免费不计费 3=正常计费
int billingStatusRank();

void init();

uint64_t daysUsed();
uint64_t oweCents();
uint64_t paidCents();
bool     badgeVisible();
bool     channelOk();

void openPayDialog();

void notifyUninstallEvent();

uint64_t deletedDays();
uint64_t chFailExemptUntilFt();
bool applyYearlyPayment();
bool recordChannelFailure();

uint64_t lastPayBonusDays();
int lastPayBonusMult();

// 捐赠永久停止计费生效中（支付成功页展示分支用）
bool permFreeActive();

// 限时免费态（构建版本首数字=0）：不计费，主动付费视为捐赠（UI 文案分支用）
bool version0FreeActive();

// 应付（分）：满整年数 × 固定年费（单一计费模式，无上限）
uint64_t oweForBillDays(uint64_t billDays);

#ifdef PAY_TESTS
void setClockForTest(uint64_t fileTime);
void setPathsForTest(const wchar_t* regKeyPath, const wchar_t* regValueName,
                     const wchar_t* r2Path, const wchar_t* r3Path);
void setMasterKeyForTest(const uint8_t key[32]);
void setBonusRandomForTest(int r);
void setVersion0ForTest(int mode);          // #2332: -1=按构建版本, 0/1=强制免费态
void setHwidForTest(const uint8_t hw[16]);  // #11350: 注入"他机"硬件ID（nullptr=恢复本机）
void setAccountNameForTest(const char* utf8Lower);  // #11350: 注入"他账户"名（空=恢复本账户）
bool versionZeroStrTest(const char* s);     // #2332: 首数字0判定纯函数
void resetForTest();
void reinitForTest();
uint64_t rawCounterForTest();
bool     lastWriteAllOkForTest();
#endif

}
