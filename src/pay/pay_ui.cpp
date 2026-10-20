#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define _WIN32_WINNT 0x0A00
#include <windows.h>

#include <algorithm>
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

enum class DlgStage : int { None = 0, Channel, Confirm, Working, Ok, Fail };

struct PayDlgData {
    DlgStage stage = DlgStage::None;
    int channel = 0;
    int plan = -1;
    uint64_t amount = 0;
    bool credited = false;
    bool checkReq = false;          // 「我已完成支付」按钮请求
    bool cancelReq = false;         // 「取消支付」按钮请求
    bool lastCheckUnknown = false;  // 上次检测无法确认（UI 提示/测试）
    uint32_t gen = 0;
};

PayDlgData g_payDlg;

ChannelApi g_api;  // install() 注册的事件驱动通道 API
void (*g_cancelHook)() = nullptr;
int g_defaultChannelOverride = -1;
int g_defaultChannelCached = -1;

const uint64_t kYearPriceCents = 3600;

bool applyPlanPayment(int plan) {
    return (PayPlan)plan == PayPlan::Year && applyYearlyPayment();
}

// 分派一次通道结果；返回 true=终态（worker 退出）。内部自锁，勿持锁调用
bool dispatchOutcome(TransferOutcome oc) {
    std::lock_guard<std::mutex> lk(g_uiMx);
    if (g_payDlg.stage != DlgStage::Working) return true;
    if (oc == TransferOutcome::Ok) {
        g_payDlg.stage = applyPlanPayment(g_payDlg.plan) ? DlgStage::Ok
                                                         : DlgStage::Fail;
    } else if (oc == TransferOutcome::Fail || oc == TransferOutcome::Timeout) {
        g_payDlg.credited = recordChannelFailure();  // 单次真实故障 → 豁免（不再×3）
        g_payDlg.stage = DlgStage::Fail;
    }
    // Pending/Unknown → 留在 Working 页等待按钮/事件
    return g_payDlg.stage != DlgStage::Working;
}

}

void setChannelApi(const ChannelApi& api) {
    std::lock_guard<std::mutex> lk(g_uiMx);
    g_api = api;
}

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
    return (PayPlan)plan == PayPlan::Year ? kYearPriceCents : 0;  // 固定年费（单一模式）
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
    g_payDlg.plan = (int)PayPlan::Year;
    g_payDlg.amount = 0;
    g_payDlg.credited = false;
    g_payDlg.checkReq = false;
    g_payDlg.cancelReq = false;
    g_payDlg.lastCheckUnknown = false;
    g_payDlg.gen++;
}

void payDlgPickChannel(int kind) {
    std::lock_guard<std::mutex> lk(g_uiMx);
    if (g_payDlg.stage == DlgStage::Channel) g_payDlg.channel = kind ? 1 : 0;
}

void payDlgAdvance() {
    std::lock_guard<std::mutex> lk(g_uiMx);
    if (g_payDlg.stage == DlgStage::Channel) g_payDlg.stage = DlgStage::Confirm;
}

void payDlgGoBack() {
    std::lock_guard<std::mutex> lk(g_uiMx);
    if (g_payDlg.stage == DlgStage::Confirm) g_payDlg.stage = DlgStage::Channel;
}

// 事件一步：处理按钮请求（check/cancel）或被动事件探测（pollEvent），
// 分派结果。仅 worker 线程/测试驱动调用；网络检测在不阻塞渲染线程处执行
//（生产=独立 worker；测试注入 api 快速无网络）。返回本次结果（None 页=Fail）
TransferOutcome payDlgPumpOnce() {
    ChannelApi api;
    ChannelRequest req = {};
    bool ck = false, cc = false;
    {
        std::lock_guard<std::mutex> lk(g_uiMx);
        if (g_payDlg.stage != DlgStage::Working) return TransferOutcome::Fail;
        ck = g_payDlg.checkReq;
        cc = g_payDlg.cancelReq;
        api = g_api;
        req.kind = g_payDlg.channel;
        req.plan = g_payDlg.plan;
        req.amountCents = g_payDlg.amount;
    }
    TransferOutcome oc = TransferOutcome::Pending;
    if (ck) {
        {
            std::lock_guard<std::mutex> lk(g_uiMx);
            g_payDlg.checkReq = false;
        }
        oc = api.check ? api.check(req) : TransferOutcome::Unknown;
        {
            std::lock_guard<std::mutex> lk(g_uiMx);
            g_payDlg.lastCheckUnknown = (oc == TransferOutcome::Unknown);
        }
        dispatchOutcome(oc);
    } else if (cc) {
        {
            std::lock_guard<std::mutex> lk(g_uiMx);
            g_payDlg.cancelReq = false;
        }
        // #10811：取消按钮也先真实检测一次（点击不代表未付款）
        oc = api.check ? api.check(req) : TransferOutcome::Unknown;
        if (oc == TransferOutcome::Ok) {
            dispatchOutcome(oc);  // 已到账 → 照常落账
        } else {
            if (api.stop) api.stop();
            std::lock_guard<std::mutex> lk(g_uiMx);
            if (g_payDlg.stage == DlgStage::Working) {
                g_payDlg.stage = DlgStage::None;  // 未确认付款 → 直接关闭对话框
                g_payDlg.gen++;
            }
        }
    } else {
        if (api.pollEvent) oc = api.pollEvent(req);  // 被动事件（paypal 回跳）
        if (oc != TransferOutcome::Pending) dispatchOutcome(oc);
    }
    return oc;
}

void payDlgCheckClicked() {
    std::lock_guard<std::mutex> lk(g_uiMx);
    if (g_payDlg.stage != DlgStage::Working || !g_api.check) return;
    g_payDlg.checkReq = true;  // 置请求，由 worker/测试 pump 消费
}

void payDlgCancelClicked() {
    std::lock_guard<std::mutex> lk(g_uiMx);
    if (g_payDlg.stage != DlgStage::Working || !g_api.check) return;
    g_payDlg.cancelReq = true;
}

void payDlgStartTransfer() {
    uint32_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(g_uiMx);
        if (g_payDlg.stage != DlgStage::Confirm) return;
        int p = g_payDlg.plan >= 0 ? g_payDlg.plan : 0;
        g_payDlg.stage = DlgStage::Working;
        g_payDlg.amount = planAmountCents(p);
        g_payDlg.credited = false;
        g_payDlg.checkReq = false;
        g_payDlg.cancelReq = false;
        g_payDlg.lastCheckUnknown = false;
        g_payDlg.gen++;
        gen = g_payDlg.gen;
    }
#ifdef PAY_UI_CORE_ONLY
    // 测试构建（手动驱动）：同步执行 start（注入 api 快速、无真实网络）
    ChannelApi api;
    ChannelRequest req = {};
    {
        std::lock_guard<std::mutex> lk(g_uiMx);
        api = g_api;
        req.kind = g_payDlg.channel;
        req.plan = g_payDlg.plan;
        req.amountCents = g_payDlg.amount;
    }
    if (api.start) dispatchOutcome(api.start(req));
#else
    std::thread([gen] {
        ChannelApi api;
        ChannelRequest req = {};
        {
            std::lock_guard<std::mutex> lk(g_uiMx);
            if (g_payDlg.stage != DlgStage::Working || g_payDlg.gen != gen) return;
            api = g_api;
            req.kind = g_payDlg.channel;
            req.plan = g_payDlg.plan;
            req.amountCents = g_payDlg.amount;
        }
        if (!api.start) return;
        if (dispatchOutcome(api.start(req))) return;  // 即时故障 → Fail 页
        // 事件驱动等待：无按钮/事件不做无脑重试（#10811）
        for (;;) {
            payDlgPumpOnce();
            bool alive;
            {
                std::lock_guard<std::mutex> lk(g_uiMx);
                alive = (g_payDlg.stage == DlgStage::Working &&
                         g_payDlg.gen == gen);
            }
            if (!alive) return;
            Sleep(200);
        }
    }).detach();
#endif
}

bool payDlgBusy() {
    std::lock_guard<std::mutex> lk(g_uiMx);
    return g_payDlg.stage == DlgStage::Working;
}

void payDlgClose() {
    {
        std::lock_guard<std::mutex> lk(g_uiMx);
        g_payDlg.stage = DlgStage::None;
        g_payDlg.gen++;
    }
    if (g_api.stop) g_api.stop();  // 结束通道会话（释放回环监听）
    if (g_cancelHook) g_cancelHook();
}

void openPayDialog() {
#ifndef PAY_UI_CORE_ONLY
    ensureEnvRegistered();
#endif
    payDlgOpen();
}

// 明文侧（keybind/debug-server）付费对话框动作分发：白名单转发到状态机，
// 与关于页/角标点击同源（语义全在密文侧）
void dialogAction(const char* act) {
    if (!act) return;
    std::string a = act;
    if (a == "open") payDlgOpen();
    else if (a == "pick_alipay") payDlgPickChannel(0);
    else if (a == "pick_paypal") payDlgPickChannel(1);
    else if (a == "next") payDlgAdvance();
    else if (a == "back") payDlgGoBack();
    else if (a == "confirm") payDlgStartTransfer();
    else if (a == "check") payDlgCheckClicked();
    else if (a == "cancel") payDlgCancelClicked();
    else if (a == "close") payDlgClose();
}

#ifdef PAY_TESTS
void setDefaultChannelForTest(int kind) { g_defaultChannelOverride = kind; }

void setChannelApiForTest(const ChannelApi& api) { setChannelApi(api); }

int payDlgStageForTest() {
    std::lock_guard<std::mutex> lk(g_uiMx);
    return (int)g_payDlg.stage;
}

bool payDlgLastCheckUnknownForTest() {
    std::lock_guard<std::mutex> lk(g_uiMx);
    return g_payDlg.lastCheckUnknown;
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
    if (ImGui::Button(_("pay.pay_now"), ImVec2(dpi(150.0f), 0))) payDlgOpen();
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
    bool lastUnknown = false;
    uint64_t amount = 0;
    {
        std::lock_guard<std::mutex> lk(g_uiMx);
        st = g_payDlg.stage;
        ch = g_payDlg.channel;
        plan = g_payDlg.plan;
        lastUnknown = g_payDlg.lastCheckUnknown;
        amount = g_payDlg.amount;
    }
    if (st == DlgStage::None) return;

    ImGuiIO& io = ImGui::GetIO();
    float ww = dpi(440.0f);
    if (ww > io.DisplaySize.x * 0.92f) ww = io.DisplaySize.x * 0.92f;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    // 高度每帧自适应内容（切页/文案长度变化即时贴合），窗口永不出现滚动条；
    // 极端超高内容以 92% 屏高封顶
    ImGui::SetNextWindowSizeConstraints(
        ImVec2(ww, 0.0f), ImVec2(ww, io.DisplaySize.y * 0.92f));
    ImGui::SetNextWindowSize(ImVec2(ww, 0), ImGuiCond_Always);
    ImGuiWindowFlags fl = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar;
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
        } else if (li.kind == 1 && !li.approveUrl.empty()) {
            ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
            ImGui::Text("%s", _("pay.browser_hint"));
            ImGui::PopTextWrapPos();
        }
        // #10811：两按钮均触发一次真实检测；未点击不自动轮询/无脑重试
        ImGui::Dummy(ImVec2(0, 8));
        float bw = (ww - ImGui::GetStyle().WindowPadding.x * 2.0f - 8.0f) * 0.5f;
        if (ImGui::Button(_("pay.cancel_pay"), ImVec2(bw, 0))) payDlgCancelClicked();
        ImGui::SameLine();
        if (ImGui::Button(_("pay.check_paid"), ImVec2(bw, 0))) payDlgCheckClicked();
        if (lastUnknown) ImGui::TextDisabled("%s", _("pay.check_pending"));
    } else if (st == DlgStage::Ok) {
        ImGui::TextColored(ImVec4(0.31f, 0.86f, 0.31f, 1.0f), "%s",
                           _("pay.pay_ok"));
        uint64_t bonus = lastPayBonusDays();
        if (bonus > 0) {
            // 捐赠奖励（内部倍率不提及）：>2年=永久停止计费 / ≤2年=暂停计费
            ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
            if (permFreeActive())
                ImGui::Text("%s", _("pay.donation_perm"));
            else
                ImGui::Text(_("pay.donation_pause"),
                            (unsigned long long)bonus);
            ImGui::PopTextWrapPos();
        }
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
