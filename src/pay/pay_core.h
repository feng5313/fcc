#pragma once

#include <cstdint>

namespace pay {

void init();

uint64_t daysUsed();
uint64_t oweCents();
uint64_t paidCents();
bool     badgeVisible();
bool     channelOk();

void openPayDialog();

enum class GiftResult { Ok, Miss, TooSoon, NotEligible };
GiftResult tryFirstMonthGift();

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
void setGiftRandomForTest(int r);
void setBonusRandomForTest(int r);
void setVersion0ForTest(int mode);          // #2332: -1=按构建版本, 0/1=强制免费态
bool versionZeroStrTest(const char* s);     // #2332: 首数字0判定纯函数
void resetForTest();
void reinitForTest();
uint64_t rawCounterForTest();
bool     lastWriteAllOkForTest();
#endif

}
