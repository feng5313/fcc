#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define _WIN32_WINNT 0x0A00
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "pay_core.h"
#include "pay_channel.h"
#include "pay_ui.h"

namespace pay {
void ensureEnvRegistered();
}

#ifndef PAY_UI_CORE_ONLY
#include "env.h"
#include "i18n.h"
#include "imgui.h"
#include "platform_win32.h"
#include "settings_ui.h"
#include "ui_theme.h"
#endif

namespace pay {

namespace {

std::mutex g_uiMx;

enum class DlgStage : int { None = 0, Channel, Plan, Confirm, Working, Ok, Fail };

struct PayDlgData {
    DlgStage stage = DlgStage::None;
    int channel = 0;
    int plan = -1;
    int strikes = 0;
    uint64_t amount = 0;
    bool credited = false;
    uint32_t gen = 0;
};

PayDlgData g_payDlg;

ChannelTransport g_transport = nullptr;
void (*g_cancelHook)() = nullptr;
int g_defaultChannelOverride = -1;
int g_defaultChannelCached = -1;

const uint64_t kOweCapCents = 7200;
const uint64_t kYearPriceCents = 3600;
const int kChannelFailStrikes = 3;

TransferOutcome defaultTransport(const ChannelRequest&) {
    Sleep(700);
    return TransferOutcome::Fail;
}

ChannelTransport activeTransport() {
    return g_transport ? g_transport : defaultTransport;
}

bool applyPlanPayment(int plan) {
    switch ((PayPlan)plan) {
    case PayPlan::Month: return applyMonthlyPayment();
    case PayPlan::Year: return applyYearlyPayment();
    case PayPlan::Settle: return applySettlePayment();
    case PayPlan::Top: return applyTopUpPayment();
    default: return false;
    }
}

}

void setChannelTransport(ChannelTransport fn) { g_transport = fn; }

void setChannelCancelHook(void (*fn)()) { g_cancelHook = fn; }

int defaultChannelKind() {
    if (g_defaultChannelOverride >= 0) return g_defaultChannelOverride;
    if (g_defaultChannelCached >= 0) return g_defaultChannelCached;
    wchar_t geo[16] = {};
    int kind = 1;
    if (GetUserDefaultGeoName(geo, 16) && wcscmp(geo, L"CN") == 0) kind = 0;
    g_defaultChannelCached = kind;
    return kind;
}

const char* currencySymbolFor(int kind) { return kind == 0 ? "\xc2\xa5" : "$"; }

std::string formatCents(uint64_t cents) {
    uint64_t whole = cents / 100;
    uint64_t frac = cents % 100;
    char buf[40];
    snprintf(buf, sizeof(buf), "%llu.%02llu",
             (unsigned long long)whole, (unsigned long long)frac);
    return std::string(buf);
}

void splitUsedDays(uint64_t days, int& y, int& m, int& d) {
    y = (int)(days / 365);
    uint64_t rem = days % 365;
    m = (int)(rem / 30);
    d = (int)(rem % 30);
}

std::string ftToDateStr(uint64_t fileTime) {
    if (fileTime == 0) return std::string();
    FILETIME ft;
    ft.dwLowDateTime = (DWORD)(fileTime & 0xFFFFFFFFULL);
    ft.dwHighDateTime = (DWORD)(fileTime >> 32);
    SYSTEMTIME st;
    if (!FileTimeToSystemTime(&ft, &st)) return std::string();
    char buf[32];
    snprintf(buf, sizeof(buf), "%04u-%02u-%02u",
             (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay);
    return std::string(buf);
}

uint64_t planAmountCents(int plan) {
    switch ((PayPlan)plan) {
    case PayPlan::Month: return priceCentsNow();
    case PayPlan::Year: return kYearPriceCents;
    case PayPlan::Settle: return oweCents();
    case PayPlan::Top: return kOweCapCents;
    default: return 0;
    }
}

bool planAvailable(int plan) {
    switch ((PayPlan)plan) {
    case PayPlan::Year: return true;
    default: return false;
    }
}

const char* uiStateStr() {
    std::lock_guard<std::mutex> lk(g_uiMx);
    switch (g_payDlg.stage) {
    case DlgStage::Channel: return "dlg:channel";
    case DlgStage::Plan: return "dlg:plan";
    case DlgStage::Confirm: return "dlg:confirm";
    case DlgStage::Working: return "dlg:paying";
    case DlgStage::Ok: return "dlg:ok";
    case DlgStage::Fail: return "dlg:fail";
    default: return "idle";
    }
}

bool payDialogActive() {
    std::lock_guard<std::mutex> lk(g_uiMx);
    return g_payDlg.stage != DlgStage::None;
}

void payDlgOpen() {
    if (g_cancelHook) g_cancelHook();
    std::lock_guard<std::mutex> lk(g_uiMx);
    g_payDlg.stage = DlgStage::Channel;
    g_payDlg.channel = defaultChannelKind();
    g_payDlg.plan = -1;
    g_payDlg.strikes = 0;
    g_payDlg.amount = 0;
    g_payDlg.credited = false;
    g_payDlg.gen++;
}

void payDlgPickChannel(int kind) {
    std::lock_guard<std::mutex> lk(g_uiMx);
    if (g_payDlg.stage == DlgStage::Channel) g_payDlg.channel = kind ? 1 : 0;
}

void payDlgPickPlan(int plan) {
    std::lock_guard<std::mutex> lk(g_uiMx);
    if (g_payDlg.stage == DlgStage::Plan && plan >= 0 && plan <= 3 &&
        planAvailable(plan))
        g_payDlg.plan = plan;
}

void payDlgAdvance() {
    std::lock_guard<std::mutex> lk(g_uiMx);
    if (g_payDlg.stage == DlgStage::Channel) {
        g_payDlg.stage = DlgStage::Plan;
        g_payDlg.plan = -1;
    } else if (g_payDlg.stage == DlgStage::Plan && g_payDlg.plan >= 0) {
        g_payDlg.stage = DlgStage::Confirm;
    }
}

void payDlgGoBack() {
    std::lock_guard<std::mutex> lk(g_uiMx);
    if (g_payDlg.stage == DlgStage::Plan) {
        g_payDlg.stage = DlgStage::Channel;
        g_payDlg.plan = -1;
    } else if (g_payDlg.stage == DlgStage::Confirm) {
        g_payDlg.stage = DlgStage::Plan;
    }
}

void payDlgStartTransfer() {
    uint32_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(g_uiMx);
        if (g_payDlg.stage != DlgStage::Confirm) return;
        int p = g_payDlg.plan >= 0 ? g_payDlg.plan : 0;
        g_payDlg.stage = DlgStage::Working;
        g_payDlg.strikes = 0;
        g_payDlg.amount = planAmountCents(p);
        g_payDlg.credited = false;
        g_payDlg.gen++;
        gen = g_payDlg.gen;
    }
#ifndef PAY_UI_CORE_ONLY
    std::thread([gen] {
        for (;;) {
            {
                std::lock_guard<std::mutex> lk(g_uiMx);
                if (g_payDlg.stage != DlgStage::Working || g_payDlg.gen != gen)
                    return;
            }
            payDlgPumpOnce();
        }
    }).detach();
#endif
}

bool payDlgBusy() {
    std::lock_guard<std::mutex> lk(g_uiMx);
    return g_payDlg.stage == DlgStage::Working;
}

TransferOutcome payDlgPumpOnce() {
    ChannelRequest req;
    req.kind = 0;
    req.plan = 0;
    req.amountCents = 0;
    {
        std::lock_guard<std::mutex> lk(g_uiMx);
        if (g_payDlg.stage != DlgStage::Working) return TransferOutcome::Fail;
        req.kind = g_payDlg.channel;
        req.plan = g_payDlg.plan;
        req.amountCents = g_payDlg.amount;
    }
    TransferOutcome oc = activeTransport()(req);
    std::lock_guard<std::mutex> lk(g_uiMx);
    if (g_payDlg.stage != DlgStage::Working) return oc;
    if (oc == TransferOutcome::Ok) {
        g_payDlg.stage = applyPlanPayment(g_payDlg.plan) ? DlgStage::Ok
                                                         : DlgStage::Fail;
        return oc;
    }
    g_payDlg.strikes++;
    if (g_payDlg.strikes >= kChannelFailStrikes) {
        g_payDlg.credited = recordChannelFailure();
        g_payDlg.stage = DlgStage::Fail;
    }
    return oc;
}

void payDlgClose() {
    {
        std::lock_guard<std::mutex> lk(g_uiMx);
        g_payDlg.stage = DlgStage::None;
        g_payDlg.gen++;
    }
    if (g_cancelHook) g_cancelHook();
}

void openPayDialog() {
#ifndef PAY_UI_CORE_ONLY
    ensureEnvRegistered();
#endif
    payDlgOpen();
}

#ifdef PAY_TESTS
void setDefaultChannelForTest(int kind) { g_defaultChannelOverride = kind; }

void setChannelTransportForTest(ChannelTransport fn) { g_transport = fn; }

int payDlgStageForTest() {
    std::lock_guard<std::mutex> lk(g_uiMx);
    return (int)g_payDlg.stage;
}
#endif

#ifndef PAY_UI_CORE_ONLY

namespace {

void registerPayEnv() {
    Env::instance().registerInt("pay.daysUsed",
        [] { return (long long)daysUsed(); }, nullptr, "已使用天数(排除删除期)");
    Env::instance().registerInt("pay.oweCents",
        [] { return (long long)oweCents(); }, nullptr, "当前欠费(分)");
    Env::instance().registerInt("pay.paidCents",
        [] { return (long long)paidCents(); }, nullptr, "累计实付(分)");
    Env::instance().registerInt("pay.rewardRemainDays",
        [] { return (long long)rewardRemainDays(); }, nullptr, "奖励免除剩余天数");
    Env::instance().registerBool("pay.starActive",
        [] { return starActive(); }, nullptr, "项目已加星");
    Env::instance().registerBool("pay.badgeVisible",
        [] { return badgeVisible(); }, nullptr, "付费角标可见");
    Env::instance().registerBool("pay.channelOk",
        [] { return channelOk(); }, nullptr, "付费通道健康");
    Env::instance().registerString("pay.uiState",
        [] { return std::string(uiStateStr()); }, nullptr, "付费UI状态(调试)");
}

}

void ensureEnvRegistered() {
    static bool s_envDone = false;
    if (s_envDone) return;
    s_envDone = true;
    registerPayEnv();
}

std::string moneyFor(int kind, uint64_t cents) {
    return std::string(currencySymbolFor(kind)) + formatCents(cents);
}

void renderAboutPaySection() {
    ensureEnvRegistered();
    uint64_t days = daysUsed();
    uint64_t delDays = deletedDays();
    uint64_t owe = oweCents();
    int y = 0, m = 0, d = 0;
    splitUsedDays(days, y, m, d);

    ImGui::Dummy(ImVec2(0, 6));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::TextColored(getAccentColor(), "%s", _("pay.title"));
    ImGui::Text(_("pay.used_for"), y, m, d);
    if (delDays > 0) {
        ImGui::SameLine();
        ImGui::TextDisabled(_("pay.excluded_days"), (int)delDays);
    }
    int ch = defaultChannelKind();
    ImGui::Text(_("pay.year_price"),
                moneyFor(ch, planAmountCents((int)PayPlan::Year)).c_str());
    ImGui::Text(_("pay.owe_estimate"), moneyFor(ch, owe).c_str());

    bool canPay = days >= 31;
    ImGui::BeginDisabled(!canPay);
    if (ImGui::Button(_("pay.pay_now"), ImVec2(dpi(150.0f), 0))) payDlgOpen();
    if (!canPay && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s", _("pay.not_month_tooltip"));
    ImGui::EndDisabled();
    if (owe == 0) {
        ImGui::TextDisabled("%s", _("pay.no_due"));
    }
    if (starActive())
        ImGui::TextColored(ImVec4(1.0f, 0.84f, 0.0f, 1.0f), "%s",
                           _("pay.star_active"));
    uint64_t ru = rewardIssueUntilFt();
    if (ru != 0)
        ImGui::TextDisabled(_("pay.issue_reward_until"), ftToDateStr(ru).c_str());
    uint64_t cu = chFailExemptUntilFt();
    if (cu != 0)
        ImGui::TextDisabled(_("pay.channel_exempt_until"), ftToDateStr(cu).c_str());
    if (owe >= kOweCapCents)
        ImGui::TextDisabled("%s", _("pay.cap_hint"));
}

void renderBadgeOverlay(const ImDrawList* dlIn, float w, float h) {
    if (w < 80.0f || h < 60.0f) return;
    if (!badgeVisible()) return;
    const char* label = _("pay.badge_label");
    ImGui::PushFont(nullptr, 18.0f);
    ImVec2 ts = ImGui::CalcTextSize(label);
    ImGui::PopFont();
    float pad = 6.0f;
    ImVec2 sz(ts.x + pad * 2.0f, ts.y + pad * 2.0f);
    if (w - 8.0f - sz.x < 0.0f || h - 8.0f - sz.y < 0.0f) return;
    ImVec2 b1(w - 8.0f - sz.x, h - 8.0f - sz.y);
    ImDrawList* dl = dlIn ? const_cast<ImDrawList*>(dlIn)
                          : ImGui::GetForegroundDrawList();
    dl->AddRectFilled(b1, ImVec2(b1.x + sz.x, b1.y + sz.y),
                      IM_COL32(0, 0, 0, 200), 3.0f);
    ImGui::PushFont(nullptr, 18.0f);
    dl->AddText(ImVec2(b1.x + pad, b1.y + pad),
                IM_COL32(255, 215, 0, 255), label);
    ImGui::PopFont();

    ImGui::SetNextWindowPos(b1);
    ImGui::SetNextWindowSize(sz);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGuiWindowFlags bf = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoBringToFrontOnFocus;
    ImGui::Begin("###PayBadgeWin", nullptr, bf);
    if (ImGui::InvisibleButton("##payBadgeHit", sz)) payDlgOpen();
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImGui::End();
    ImGui::PopStyleVar();
}

void renderPayDialogWindow() {
    DlgStage st;
    int ch = 0;
    int plan = -1;
    int strikes = 0;
    uint64_t amount = 0;
    {
        std::lock_guard<std::mutex> lk(g_uiMx);
        st = g_payDlg.stage;
        ch = g_payDlg.channel;
        plan = g_payDlg.plan;
        strikes = g_payDlg.strikes;
        amount = g_payDlg.amount;
    }
    if (st == DlgStage::None) return;

    ImGuiIO& io = ImGui::GetIO();
    float ww = dpi(440.0f);
    if (ww > io.DisplaySize.x * 0.92f) ww = io.DisplaySize.x * 0.92f;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(ww, 0), ImGuiCond_Appearing);
    ImGuiWindowFlags fl = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoSavedSettings;
    bool busy = (st == DlgStage::Working);
    bool open = true;
    char title[96];
    snprintf(title, sizeof(title), "%s###PayDialogWin", _("pay.dlg_title"));
    if (busy) {
        ImGui::Begin(title, nullptr, fl);
    } else {
        ImGui::Begin(title, &open, fl);
    }
    if (!open) {
        ImGui::End();
        payDlgClose();
        return;
    }

    if (st == DlgStage::Channel) {
        int def = defaultChannelKind();
        ImGui::TextColored(getAccentColor(), "%s", _("pay.channel_page"));
        ImGui::Dummy(ImVec2(0, 4));
        std::string alipay = _("pay.channel_alipay");
        if (def == 0)
            alipay += std::string(" (") + _("pay.recommended") + ")";
        std::string paypal = _("pay.channel_paypal");
        if (def == 1)
            paypal += std::string(" (") + _("pay.recommended") + ")";
        if (ImGui::RadioButton(alipay.c_str(), ch == 0)) payDlgPickChannel(0);
        if (ImGui::RadioButton(paypal.c_str(), ch == 1)) payDlgPickChannel(1);
        ImGui::Dummy(ImVec2(0, 8));
        float bw = (ww - ImGui::GetStyle().WindowPadding.x * 2.0f - 8.0f) * 0.5f;
        if (ImGui::Button(_("pay.cancel"), ImVec2(bw, 0))) payDlgClose();
        ImGui::SameLine();
        if (ImGui::Button(_("pay.next"), ImVec2(bw, 0))) payDlgAdvance();
    } else if (st == DlgStage::Plan) {
        ImGui::TextColored(getAccentColor(), "%s", _("pay.plan_page"));
        ImGui::Dummy(ImVec2(0, 4));
        for (int p = 0; p < 4; p++) {
            if (!planAvailable(p)) continue;
            uint64_t amt = planAmountCents(p);
            char buf[128];
            snprintf(buf, sizeof(buf), _("pay.plan_year"),
                     moneyFor(ch, amt).c_str());
            bool picked = (plan == p);
            if (picked) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.26f, 0.59f, 0.98f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
            }
            if (ImGui::Button(buf, ImVec2(-1, 0))) payDlgPickPlan(p);
            if (picked) {
                ImGui::PopStyleColor(2);
            }
        }
        ImGui::Dummy(ImVec2(0, 8));
        float bw = (ww - ImGui::GetStyle().WindowPadding.x * 2.0f - 8.0f) * 0.5f;
        if (ImGui::Button(_("pay.back"), ImVec2(bw, 0))) payDlgGoBack();
        ImGui::SameLine();
        ImGui::BeginDisabled(plan < 0);
        if (ImGui::Button(_("pay.next"), ImVec2(bw, 0))) payDlgAdvance();
        ImGui::EndDisabled();
    } else if (st == DlgStage::Confirm) {
        uint64_t amt = planAmountCents(plan >= 0 ? plan : 0);
        ImGui::TextColored(getAccentColor(), "%s", _("pay.confirm_page"));
        ImGui::Dummy(ImVec2(0, 4));
        ImGui::Text(_("pay.confirm_channel"),
                    ch == 0 ? _("pay.channel_alipay") : _("pay.channel_paypal"));
        ImGui::Dummy(ImVec2(0, 2));
        ImGui::Text(_("pay.confirm_amount"), moneyFor(ch, amt).c_str());
        ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
        ImGui::TextDisabled("%s", _("pay.early_pay_hint"));
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 8));
        float bw = (ww - ImGui::GetStyle().WindowPadding.x * 2.0f - 8.0f) * 0.5f;
        if (ImGui::Button(_("pay.back"), ImVec2(bw, 0))) payDlgGoBack();
        ImGui::SameLine();
        if (ImGui::Button(_("pay.confirm_pay"), ImVec2(bw, 0)))
            payDlgStartTransfer();
    } else if (st == DlgStage::Working) {
        channel::LiveInfo li = channel::liveInfo();
        if (li.kind == 1 && li.phase == 5 && li.active) {
            ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
            ImGui::Text("%s", _("pay.pp_hosted_hint"));
            ImGui::PopTextWrapPos();
            ImGui::TextDisabled(_("pay.confirm_amount"),
                                moneyFor(ch, amount).c_str());
            ImGui::Dummy(ImVec2(0, 8));
            float bw = (ww - ImGui::GetStyle().WindowPadding.x * 2.0f - 8.0f) * 0.5f;
            if (ImGui::Button(_("pay.pp_paid_confirm"), ImVec2(bw, 0)))
                channel::confirmHostedPayment();
            ImGui::SameLine();
            if (ImGui::Button(_("pay.cancel_pay"), ImVec2(bw, 0))) payDlgClose();
        } else {
            double ph = fmod(ImGui::GetTime() * 0.6, 1.0);
            ImGui::ProgressBar((float)ph, ImVec2(-1, 0));
            ImGui::Text(_("pay.paying"), strikes + 1);
            if (li.kind == 0 && li.qrSide > 0) {
                float avail = ww - ImGui::GetStyle().WindowPadding.x * 2.0f;
                float disp = dpi(180.0f);
                if (disp > avail) disp = avail;
                float cell = disp / (float)li.qrSide;
                ImVec2 p0 = ImGui::GetCursorScreenPos();
                ImDrawList* dl = ImGui::GetWindowDrawList();
                dl->AddRectFilled(p0, ImVec2(p0.x + disp, p0.y + disp),
                                  IM_COL32(255, 255, 255, 255));
                for (int y = 0; y < li.qrSide; y++) {
                    for (int x = 0; x < li.qrSide; x++) {
                        if (!li.qrModules[(size_t)y * (size_t)li.qrSide + x])
                            continue;
                        dl->AddRectFilled(
                            ImVec2(p0.x + (float)x * cell, p0.y + (float)y * cell),
                            ImVec2(p0.x + (float)(x + 1) * cell + 0.5f,
                                   p0.y + (float)(y + 1) * cell + 0.5f),
                            IM_COL32(0, 0, 0, 255));
                    }
                }
                ImGui::Dummy(ImVec2(disp, disp));
                ImGui::Text("%s", _("pay.qr_hint"));
                ImGui::TextDisabled(_("pay.poll_status"), li.polls, li.pollMax);
            } else if (li.kind == 1 && !li.approveUrl.empty()) {
                ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
                ImGui::Text("%s", _("pay.browser_hint"));
                ImGui::PopTextWrapPos();
                ImGui::TextDisabled(_("pay.poll_status"), li.polls, li.pollMax);
            }
        }
    } else if (st == DlgStage::Ok) {
        ImGui::TextColored(ImVec4(0.31f, 0.86f, 0.31f, 1.0f), "%s",
                           _("pay.pay_ok"));
        uint64_t bonus = lastPayBonusDays();
        if (bonus > 0)
            ImGui::Text(_("pay.bonus_days"), (unsigned long long)bonus,
                        lastPayBonusMult());
        ImGui::Dummy(ImVec2(0, 8));
        if (ImGui::Button(_("pay.close"), ImVec2(-1, 0))) payDlgClose();
    } else if (st == DlgStage::Fail) {
        ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
        ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.2f, 1.0f), "%s",
                           _("pay.channel_fail_credit"));
        ImGui::PopTextWrapPos();
        ImGui::TextDisabled("%s", _("pay.pay_failed"));
        ImGui::Dummy(ImVec2(0, 8));
        if (ImGui::Button(_("pay.about_link"), ImVec2(-1, 0))) {
            payDlgClose();
            openSettingsToAbout();
        }
        if (ImGui::Button(_("pay.close"), ImVec2(-1, 0))) payDlgClose();
    }
    ImGui::End();
}

void renderBadgeAndDialogs(const struct ImDrawList* dl, float w, float h) {
    ensureEnvRegistered();
    renderBadgeOverlay(dl, w, h);
    renderPayDialogWindow();
}


#else

void ensureEnvRegistered() {}

void renderAboutPaySection() {}

void renderBadgeAndDialogs(const struct ImDrawList*, float, float) {}

#endif

}
