#pragma once

#include <cstdint>
#include <string>

struct ImDrawList;

namespace pay {

void renderAboutPaySection();
void renderBadgeAndDialogs(const ImDrawList*, float w, float h);

enum class TransferOutcome : int { Ok = 0, Timeout, Fail };
enum class PayPlan : int { Year = 0 };  // 单一计费模式：仅年度付费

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

uint64_t planAmountCents(int plan);
bool planAvailable(int plan);

const char* uiStateStr();
bool payDialogActive();

void payDlgOpen();
void payDlgPickChannel(int kind);
void payDlgPickPlan(int plan);
void payDlgAdvance();
void payDlgGoBack();
void payDlgStartTransfer();
bool payDlgBusy();
TransferOutcome payDlgPumpOnce();
void payDlgClose();

#ifdef PAY_TESTS
void setDefaultChannelForTest(int kind);
void setChannelTransportForTest(ChannelTransport fn);
int payDlgStageForTest();
#endif

}
