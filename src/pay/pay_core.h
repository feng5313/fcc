#pragma once

#include <cstdint>

namespace pay {

void init();

uint64_t daysUsed();
uint64_t oweCents();
uint64_t paidCents();
int64_t  rewardRemainDays();
bool     starActive();
bool     badgeVisible();
bool     channelOk();

void openPayDialog();
bool onIssueSubmitted(const char* issueUrl, const uint8_t stackFp[16]);
void reportStarCheck(bool starred);

enum class GiftResult { Ok, Miss, TooSoon, NotEligible };
GiftResult tryFirstMonthGift();

void notifyUninstallEvent();

uint64_t deletedDays();
uint64_t rewardIssueUntilFt();
uint64_t chFailExemptUntilFt();
bool applyYearlyPayment();
bool recordChannelFailure();

uint64_t lastPayBonusDays();
int lastPayBonusMult();

// 应付（分）：满整年数 × 固定年费（单一计费模式，无上限）
uint64_t oweForBillDays(uint64_t billDays);

#ifdef PAY_TESTS
void setClockForTest(uint64_t fileTime);
void setPathsForTest(const wchar_t* regKeyPath, const wchar_t* regValueName,
                     const wchar_t* r2Path, const wchar_t* r3Path);
void setMasterKeyForTest(const uint8_t key[32]);
void setGiftRandomForTest(int r);
void setBonusRandomForTest(int r);
void resetForTest();
void reinitForTest();
uint64_t rawCounterForTest();
bool     lastWriteAllOkForTest();
#endif

}
