#pragma once

#include <cstdint>
#include <string>

struct ImDrawList;

namespace pay {

void renderAboutPaySection();
void renderBadgeAndDialogs(const ImDrawList*, float w, float h);

enum class TransferOutcome : int { Ok = 0, Timeout, Fail };
enum class PayPlan : int { Month = 0, Year, Settle, Top };

struct ChannelRequest {
    int kind;
    int plan;
    uint64_t amountCents;
};

using ChannelTransport = TransferOutcome (*)(const ChannelRequest&);

void setChannelTransport(ChannelTransport fn);
void setChannelCancelHook(void (*fn)());

int defaultChannelKind();
const char* currencySymbolFor(int kind);
std::string formatCents(uint64_t cents);
void splitUsedDays(uint64_t days, int& y, int& m, int& d);
std::string ftToDateStr(uint64_t fileTime);

int giftTextCount();
const char* giftTextKey(int index);
int giftWaitSecs();
double giftTextBoundary(int step, uint64_t seed);
int giftTextIndexAt(double elapsed, uint64_t seed);

uint64_t planAmountCents(int plan);
bool planAvailable(int plan);

const char* uiStateStr();
bool payDialogActive();
bool giftDialogActive();

void payDlgOpen();
void payDlgPickChannel(int kind);
void payDlgPickPlan(int plan);
void payDlgAdvance();
void payDlgGoBack();
void payDlgStartTransfer();
bool payDlgBusy();
TransferOutcome payDlgPumpOnce();
void payDlgClose();

void giftDlgOpen(uint64_t seed, double nowSec);
void giftDlgTick(double nowSec);
void giftDlgConfirm();
void giftDlgClose();

#ifdef PAY_TESTS
void setDefaultChannelForTest(int kind);
void setChannelTransportForTest(ChannelTransport fn);
int payDlgStageForTest();
int giftDlgStageForTest();
#endif

}
