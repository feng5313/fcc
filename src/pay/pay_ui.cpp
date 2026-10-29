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
#include <vector>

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
#include "ui_theme.h"
#endif

namespace pay {

namespace {

std::mutex g_uiMx;

enum class DlgStage : int { None = 0, Confirm = 1, Working, Ok, Fail };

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
        // #11336 主动流程落账成功 → 同步更新订单账本（无登记则静默忽略）
        if (g_payDlg.stage == DlgStage::Ok) {
            const std::string no = channel::liveInfo().outTradeNo;
            if (!no.empty()) orderMarkSettled(no.c_str());
        }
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

// 界面语言=简体中文？（生产=界面语言设置 zh_CN；测试构建=系统 UI 语言近似）
bool i18nCurrentLanguageCodeIsZhCn();  // 生产段后置定义
static bool uiLangSimplifiedChinese() {
#ifndef PAY_UI_CORE_ONLY
    return i18nCurrentLanguageCodeIsZhCn();
#else
    LANGID lg = GetUserDefaultUILanguage();
    return PRIMARYLANGID(lg) == LANG_CHINESE &&
           (SUBLANGID(lg) == SUBLANG_CHINESE_SIMPLIFIED ||
            SUBLANGID(lg) == SUBLANG_CHINESE_SINGAPORE);
#endif
}

// 风主钦定（最高优先级）：当且仅当 地址为中国大陆 且 语言为简体中文
// → 人民币区（支付宝）；其余一律美元区（PayPal）。不缓存（语言可运行期切换）
int defaultChannelKind() {
    if (g_defaultChannelOverride >= 0) return g_defaultChannelOverride;
    wchar_t geo[16] = {};
    bool cnGeo = GetUserDefaultGeoName(geo, 16) && wcscmp(geo, L"CN") == 0;
    return (cnGeo && uiLangSimplifiedChinese()) ? 0 : 1;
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
    g_payDlg.stage = DlgStage::Confirm;   // 无通道选择页：开即确认页（自动决策）
    g_payDlg.channel = defaultChannelKind();
    g_payDlg.plan = (int)PayPlan::Year;
    g_payDlg.amount = 0;
    g_payDlg.credited = false;
    g_payDlg.checkReq = false;
    g_payDlg.cancelReq = false;
    g_payDlg.lastCheckUnknown = false;
    g_payDlg.gen++;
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

// 界面语言设置=简体中文（defaultChannelKind 人民币区判定用；
// 非 static：供上方 defaultChannelKind 引用，外部链接一致）
bool i18nCurrentLanguageCodeIsZhCn() {
    return I18n::instance().currentLanguageCode() == "zh_CN";
}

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

// 黄字黑描边提示（#11688 风主钦定）：drawlist 手绘，UTF-8 安全贪心折行，自占布局
static int utf8CharBytes(char c) {
    unsigned char b = (unsigned char)c;
    if (b < 0x80) return 1;
    if (b >= 0xC0 && b < 0xE0) return 2;
    if (b >= 0xE0 && b < 0xF0) return 3;
    if (b >= 0xF0) return 4;
    return 1;  // 残断续字节防御（正规 UTF-8 文本不会走到）
}

static const char* wrapEndFits(const char* p, const char* end, float maxw) {
    ImFont* font = ImGui::GetFont();
    const float fs = ImGui::GetFontSize();
    const char* last = p;
    const char* i = p;
    while (i < end) {
        const char* nx = i + utf8CharBytes(*i);
        if (nx > end) break;
        if (font->CalcTextSizeA(fs, 1e9f, 0.0f, p, nx).x > maxw) break;
        last = nx;
        i = nx;
    }
    return last;
}

void textYellowOutlined(const char* text) {
    if (!text || !text[0]) { ImGui::NewLine(); return; }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float fs = ImGui::GetFontSize();
    const float lineH = ImGui::GetTextLineHeight() + ImGui::GetStyle().ItemInnerSpacing.y;
    const float avail = ImGui::GetContentRegionAvail().x;
    const ImVec2 start = ImGui::GetCursorScreenPos();
    float y = start.y, maxW = 0.0f;
    const char* p = text;
    while (*p) {
        const char* nl = strchr(p, '\n');
        const char* segEnd = nl ? nl : p + strlen(p);
        const char* cut = wrapEndFits(p, segEnd, avail);
        if (cut == p && nl == p) cut = p + 1;          // 空行（连续换行）
        char line[512];
        size_t n = (size_t)(cut - p);
        if (n >= sizeof(line)) n = sizeof(line) - 1;
        memcpy(line, p, n);
        line[n] = '\0';
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx)
                if ((dx || dy) && line[0])
                    dl->AddText(ImVec2(start.x + dx, y + dy), IM_COL32(0, 0, 0, 255), line);
        if (line[0])
            dl->AddText(ImVec2(start.x, y), IM_COL32(255, 255, 0, 255), line);
        maxW = (std::max)(maxW, ImGui::GetFont()->CalcTextSizeA(fs, 1e9f, 0.0f, line).x);
        y += lineH;
        if (nl && nl == cut) p = nl + 1;               // 跳到下一行文本
        else if (!*cut) break;
        else p = cut;                                  // 贪心续行（折行点）
    }
    ImGui::Dummy(ImVec2(maxW, y - start.y));
}

// #11336 关于页状态行：付费状态（每笔成功支付一行，明细=金额·通道·日期）+
// 计费状态（常显：永久停止/暂停剩余天数/限时免费不计费/正常计费，对齐 LICENSE 术语）
// #11343 风主令：本函数每帧在渲染线程调用，只读内存快照，账本注册表 I/O 全在后台
void renderPayStatusLines() {
    std::vector<OrderRec> all;
    ledgerSnapshot(all);
    for (const auto& r : all) {
        if (r.status != 1) continue;
        std::string detail = moneyFor(r.channel, r.amountCents);
        detail += " \xc2\xb7 ";
        detail += r.channel == 0 ? _("pay.channel_alipay") : _("pay.channel_paypal");
        detail += " \xc2\xb7 ";
        detail += ftToDateStr(r.createdFt);
        ImGui::Text(_("pay.status_paid"), detail.c_str());
    }
    const char* bs;
    switch (billingStatusRank()) {
        case 0: bs = _("pay.billing_perm"); break;
        case 1: {
            static char buf[96];
            snprintf(buf, sizeof(buf), _("pay.billing_paused"),
                     (unsigned long long)pauseDaysRemaining());
            bs = buf;
            break;
        }
        case 2: bs = _("pay.billing_free"); break;
        default: bs = _("pay.billing_normal"); break;
    }
    ImGui::Text(_("pay.status_billing"), bs);
}

void renderAboutPaySection() {
    ensureEnvRegistered();
    uint64_t days = daysUsed();
    int y = 0, m = 0, d = 0;
    splitUsedDays(days, y, m, d);

    ImGui::Dummy(ImVec2(0, 6));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::TextColored(getAccentColor(), "%s", _("pay.title"));
    ImGui::Text(_("pay.used_for"), y, m, d);
    renderPayStatusLines();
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
    static bool s_dlgPopupOpen = false;   // 当前会话已发 OpenPopup（#11688 独占）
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
    if (st == DlgStage::None) { s_dlgPopupOpen = false; return; }

    ImGuiIO& io = ImGui::GetIO();
    // #11688 风主令：窗口宽度随内容自适应（基线 dpi(440)，按当前页按钮行/标题的
    // 字体实测宽扩展——分辨率/DPI/用户字体大小变化均自适应），92% 屏宽封顶；
    // 高度维持每帧内容自适应
    ImFont* font = ImGui::GetFont();
    const float fsz = ImGui::GetFontSize();
    auto tw = [&](const char* s) { return font->CalcTextSizeA(fsz, 1e9f, 0.0f, s).x; };
    const float padX = ImGui::GetStyle().WindowPadding.x * 2.0f;
    const float fpadX = ImGui::GetStyle().FramePadding.x * 2.0f;
    const float gapX = ImGui::GetStyle().ItemSpacing.x;
    float ww = dpi(440.0f);
    const char* btnA = nullptr;
    const char* btnB = nullptr;
    switch (st) {
    case DlgStage::Confirm: btnA = _("pay.cancel"); btnB = _("pay.confirm_pay"); break;
    case DlgStage::Working: btnA = _("pay.cancel_pay"); btnB = _("pay.check_paid"); break;
    default: break;
    }
    if (btnA && btnB)
        ww = (std::max)(ww, tw(btnA) + tw(btnB) + fpadX * 2.0f + gapX + padX);
    if (st == DlgStage::Confirm)
        ww = (std::max)(ww, tw(_("pay.confirm_page")) + padX);
    else if (st == DlgStage::Ok)
        ww = (std::max)(ww, tw(_("pay.pay_ok")) + padX);
    else if (st == DlgStage::Fail)
        ww = (std::max)(ww, tw(_("pay.pay_failed")) + padX);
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
    // #11688 风主令：置顶+独占——官方 modal popup（阻挡其后所有交互，弹窗层置顶）；
    // 首帧发 OpenPopup（id=###后缀稳定，译名变化不受影响），仅按钮流可控关闭
    if (!s_dlgPopupOpen) { ImGui::OpenPopup(title); s_dlgPopupOpen = true; }
    if (!ImGui::BeginPopupModal(title, busy ? nullptr : &open, fl)) return;
    if (!open) {
        ImGui::EndPopup();
        payDlgClose();
        return;
    }

    if (st == DlgStage::Confirm) {
        // 无通道选择页：通道由 地理位置CN+界面语言zh_CN（人民币区）自动决策
        uint64_t amt = planAmountCents(plan >= 0 ? plan : 0);
        ImGui::TextColored(getAccentColor(), "%s", _("pay.confirm_page"));
        ImGui::Dummy(ImVec2(0, 4));
        ImGui::Text(_("pay.confirm_channel"),
                    ch == 0 ? _("pay.channel_alipay") : _("pay.channel_paypal"));
        ImGui::Dummy(ImVec2(0, 2));
        ImGui::Text(_("pay.confirm_amount"), moneyFor(ch, amt).c_str());
        ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
        // 免费态（0.x）：本账户尚未计费，主动付费视为捐赠——黄色黑边警示（#11688）；
        // 其余为常规捐赠提示（灰字维持原样）
        if (version0FreeActive())
            textYellowOutlined(_("pay.donation_notice"));
        else
            ImGui::TextDisabled("%s", _("pay.early_pay_hint"));
        ImGui::PopTextWrapPos();
        // #2332 风主令：当日最多生成 5 笔支付订单，超出报错并禁用确认（读内存快照）
        const bool dailyBlocked = ordersTodayCount() >= 5;
        if (dailyBlocked)
            ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.2f, 1.0f), "%s",
                               _("pay.daily_limit"));
        ImGui::Dummy(ImVec2(0, 8));
        float bw = (ww - ImGui::GetStyle().WindowPadding.x * 2.0f - 8.0f) * 0.5f;
        if (ImGui::Button(_("pay.cancel"), ImVec2(bw, 0))) payDlgClose();
        ImGui::SameLine();
        ImGui::BeginDisabled(dailyBlocked);
        if (ImGui::Button(_("pay.confirm_pay"), ImVec2(bw, 0)))
            payDlgStartTransfer();
        ImGui::EndDisabled();
    } else if (st == DlgStage::Working) {
        channel::LiveInfo li = channel::liveInfo();
        if (li.kind == 0 && li.qrSide > 0) {
            float avail = ww - ImGui::GetStyle().WindowPadding.x * 2.0f;
            float disp = dpi(180.0f);
            if (disp > avail) disp = avail;
            float cell = disp / (float)li.qrSide;
            ImVec2 p0 = ImGui::GetCursorScreenPos();
            float cw = ImGui::GetWindowContentRegionMax().x - ImGui::GetWindowContentRegionMin().x;
            float ox = (cw - disp) * 0.5f;  // #11336 风主令：二维码居中显示
            if (ox < 0.f) ox = 0.f;
            p0.x += ox;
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
            ImGui::Dummy(ImVec2(disp + ox * 2.0f, disp));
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
        if (permFreeActive() || bonus > 0) {
            // 捐赠奖励（内部倍率不提及）：永久停止计费=既有 perm 提示（含免费期捐赠）
            // /暂停计费按天数提示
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
        // #10820：仅用户语义——机制说明（豁免/提醒延迟等）一律不进 UI
        ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
        ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.2f, 1.0f), "%s",
                           _("pay.pay_failed"));
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 8));
        if (ImGui::Button(_("pay.close"), ImVec2(-1, 0))) payDlgClose();
    }
    ImGui::EndPopup();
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
