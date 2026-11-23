// =====================================================================================
// wish_ui.cpp — 关于页「愿望树」区块（#13745）：折叠默认关闭、矢量五角星星数（imgui
// 字体无 emoji 字形，手绘黄填充+橙边）、行内动作超链接（支持绿/反对红，#13840）、
// 2048 字节文本限制（超出才提示）、显示更多（后继排名 30 分支）。星数为 0 时消耗星动作
// 不再禁用（#14011）：hover 提示照常显示，点击仅弹 toast 不执行；发布需 ≥10 字节。
// 网络与状态全在 pay::site；本文件只呈现。异步动作在 detach 线程执行（渲染线程不阻塞）。
// =====================================================================================
#include "wish_ui.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "imgui.h"
#include "ui_tooltip.h"  // uiTip: 悬浮提示自动换行(#2829)
#include "i18n.h"
#include "pay/pay_site.h"
#include "platform_win32.h"  // dpi()
#include "ui_theme.h"        // getAccentColor()
#include "viewer.h"          // g_viewer.showToast（#14011 无星点击提示）

#include <windows.h>  // ShellExecuteW（进展 PR 链接打开）

namespace wish {
namespace {

constexpr int kMaxDepth = 8;   // UI 递归渲染深度上限（服务端分支层深上限 16）
constexpr float kIndent = 12.0f;   // 每层缩进（px，按 dpi）

// 行底色按行序轮换：极淡蓝→极淡绿→极淡青（风主指示：区分不同行的愿望）
const ImVec4 kRowTints[3] = {
    ImVec4(0.30f, 0.48f, 0.85f, 0.10f),
    ImVec4(0.32f, 0.70f, 0.42f, 0.10f),
    ImVec4(0.30f, 0.66f, 0.72f, 0.10f),
};

// 动作超链接高亮色（#13840 风主令：支持绿、反对红；分支愿望用 ui_theme 强调色）
const ImVec4 kSupGreen(0.24f, 0.78f, 0.40f, 1.0f);
const ImVec4 kNegRed(0.92f, 0.34f, 0.34f, 1.0f);
const ImVec4 kSkyBlue(0.529f, 0.808f, 0.922f, 1.0f);   // 天蓝 #87CEEB：愿望进展高亮（风主令）

constexpr int kPauseStars = 5;   // 暂停计费所需星数（UI 提示阈值，与 pay_core kWishPauseStars 同值）

// tintFor — 行底色；暗主题下加亮 50%（rgb/alpha ×1.5，截到 1.0，风主指示）
ImVec4 tintFor(int i, bool dark) {
    ImVec4 c = kRowTints[i];
    if (dark) {
        c.x = std::min(1.0f, c.x * 1.5f);
        c.y = std::min(1.0f, c.y * 1.5f);
        c.z = std::min(1.0f, c.z * 1.5f);
        c.w = std::min(1.0f, c.w * 1.5f);
    }
    return c;
}

std::map<int64_t, bool> g_collapsed;   // 愿望折叠态（默认全展开；进程会话内保持）

// 行内详情（#13853 风主令：长愿望点击在行下方展开完整文本，点击框外收起）：
// 当前展开的愿望 id、详情框屏幕矩形（点击外部判定）、展开当帧（防点开即被自身点击关闭）
int64_t g_detailId = -1;
ImVec2 g_detailRectMin(0, 0), g_detailRectMax(0, 0);
int g_detailOpenFrame = -1;

// expandSubtree — 递归展开整个子树（右键菜单"展开"）
void expandSubtree(const std::map<int64_t, std::vector<const pay::site::WishNode*>>& kids,
                   int64_t id) {
    g_collapsed[id] = false;
    auto it = kids.find(id);
    if (it != kids.end())
        for (const auto* c : it->second) expandSubtree(kids, c->id);
}

// branchText — 本条+全部后代文本（按层缩进，右键菜单"复制分支"）
void branchText(std::string& out,
                const std::map<int64_t, std::vector<const pay::site::WishNode*>>& kids,
                const pay::site::WishNode* n, int depth) {
    out += std::string((size_t)depth * 2, ' ');
    out += n->text;
    out += "\n";
    auto it = kids.find(n->id);
    if (it != kids.end())
        for (const auto* c : it->second) branchText(out, kids, c, depth + 1);
}

struct Composer {
    int64_t parentId = -1;   // -1=未激活；0=根分支；>0=该愿望下的分支
    std::string buf;
    bool truncNotice = false;
};

Composer g_comp;

constexpr size_t kMinPublishBytes = 10;  // 发布最短字节数（过短无意义，UI 门控）

// starPts — 五角星 10 顶点（外半径 r、内凹点 r*0.382、尖端朝上）：实心/空心星共用几何
void starPts(ImVec2* pts, ImVec2 c, float r) {
    constexpr float kPi = 3.14159265358979323846f;  // IM_PI 在 imgui_internal.h，本文件不依赖
    const float ri = r * 0.382f;
    for (int i = 0; i < 10; ++i) {
        const float a = -kPi / 2.0f + (float)i * (kPi / 5.0f);
        const float rad = (i & 1) ? ri : r;
        pts[i] = ImVec2(c.x + rad * std::cos(a), c.y + rad * std::sin(a));
    }
}

// drawStar — imgui 矢量五角星（黄填充+橙边）
void drawStar(ImDrawList* dl, ImVec2 c, float r) {
    const ImU32 fill = ImGui::ColorConvertFloat4ToU32(ImVec4(1.00f, 0.80f, 0.25f, 1.0f));
    const ImU32 edge = ImGui::ColorConvertFloat4ToU32(ImVec4(0.92f, 0.52f, 0.12f, 1.0f));
    ImVec2 pts[10];
    starPts(pts, c, r);
    dl->AddConvexPolyFilled(pts, 10, fill);
    dl->AddPolyline(pts, 10, edge, ImDrawFlags_Closed, dpi(1.2f));
}

// drawStarHollow — 空心愿望星（#14101 风主令：已消耗计数标记，仅橙描边不填充）
void drawStarHollow(ImDrawList* dl, ImVec2 c, float r) {
    const ImU32 edge = ImGui::ColorConvertFloat4ToU32(ImVec4(0.92f, 0.52f, 0.12f, 1.0f));
    ImVec2 pts[10];
    starPts(pts, c, r);
    dl->AddPolyline(pts, 10, edge, ImDrawFlags_Closed, dpi(1.2f));
}

// 愿望树灰字提亮色（风主令）：全树次要文字只比正文（"愿望树"标题同级 ImGuiCol_Text）
// 暗约 10%——正文色向窗口底色插值 10%，替代主题默认 TextDisabled（过暗）。
ImVec4 wishDimCol() {
    const ImVec4& a = ImGui::GetStyle().Colors[ImGuiCol_Text];
    const ImVec4& b = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];
    return ImVec4(a.x + (b.x - a.x) * 0.10f, a.y + (b.y - a.y) * 0.10f,
                  a.z + (b.z - a.z) * 0.10f, a.w);
}
void wishTextDim(const char* s) { ImGui::TextColored(wishDimCol(), "%s", s); }

// starsTipSeg — hover 提示内"词 + 愿望星图标 + 数量"段（#14101；hollow=空心星已消耗）
void starsTipSeg(const char* label, int n, bool hollow) {
    ImGui::TextUnformatted(label);
    ImGui::SameLine(0, 0);
    const float fs = ImGui::GetFontSize();
    const float r = fs * 0.42f;
    const ImVec2 sp = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(r * 2.0f + fs * 0.15f, fs));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 cc(sp.x + r, sp.y + fs * 0.5f);
    if (hollow) drawStarHollow(dl, cc, r);
    else drawStar(dl, cc, r);
    ImGui::SameLine(0, 0);
    ImGui::Text(" %d", n);
}

// starCount — 行内矢量星 + 星数：单个 Dummy 预留总宽，图标与数字均由 draw list
// 固定偏移绘制（风主指示：星与数字之间不得换行）。有反对时 hover 提示支持/反对数（#13827）。
void starCount(int n, int sup, int neg) {
    const float fs = ImGui::GetFontSize();
    const float r = fs * 0.46f;
    const std::string cnt = std::to_string(n);
    const float cntW = fs * 0.55f * (float)cnt.size();
    const ImVec2 scr = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(r * 2.0f + fs * 0.3f + cntW, fs));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    drawStar(dl, ImVec2(scr.x + r, scr.y + fs * 0.5f), r);
    dl->AddText(ImVec2(scr.x + r * 2.0f + fs * 0.3f, scr.y),
                ImGui::GetColorU32(wishDimCol()), cnt.c_str());
    if (neg > 0 && ImGui::IsItemHovered()) {   // #13840：支持绿/反对红高亮，数字保持默认色
        ImGui::BeginTooltip();
        ImGui::TextColored(kSupGreen, "%s", _("wish.support"));
        ImGui::SameLine(0, 0); ImGui::Text(" %d · ", sup);
        ImGui::SameLine(0, 0); ImGui::TextColored(kNegRed, "%s", _("wish.negate"));
        ImGui::SameLine(0, 0); ImGui::Text(" %d", neg);
        ImGui::EndTooltip();
    }
}

// actionLink — 行内动作超链接（#13840 风主令：取代按钮形式，行高即字高，英文对照行得以
// 紧跟中文行 1px）。hover：手型+下划线+提示；disabled 灰显不响应、无提示（同旧禁用按钮）。
// hot（可选）：回报本帧是否被 hover（#13876：行非按钮区点击切换折叠须排除链接区）。
bool actionLink(const char* label, const ImVec4& col, bool enabled, const char* tip,
                bool* hot = nullptr) {
    if (!enabled) {
        wishTextDim(label);
        if (hot && ImGui::IsItemHovered()) *hot = true;
        return false;
    }
    ImGui::TextColored(col, "%s", label);
    if (ImGui::IsItemHovered()) {
        if (hot) *hot = true;
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        const ImVec2 mn = ImGui::GetItemRectMin(), mx = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddLine(ImVec2(mn.x, mx.y - dpi(1.0f)), mx,
                                            ImGui::ColorConvertFloat4ToU32(col), dpi(1.0f));
        if (tip) uiTip("%s", tip);
    }
    return ImGui::IsItemClicked(ImGuiMouseButton_Left);
}

// wishResizeCb — std::string 编辑缓冲扩容回调（固定 capacity 传 size()+1 时空串容量=1，
// ImGui 限 text_len ≤ capacity-1 → 任何键入被拒，即"输入框无法输入"根因）。
int wishResizeCb(ImGuiInputTextCallbackData* data) {   // 本 imgui 版本签名无 ctx 首参（imgui.h:286）
    if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
        auto* s = static_cast<std::string*>(data->UserData);
        s->resize(data->BufTextLen);
        data->Buf = s->data();
    }
    return 0;
}

const char* resultMsg(pay::site::WishResult r) {
    switch (r) {
    case pay::site::WishRejected:  return _("wish.rejected");
    case pay::site::WishNoStar:    return _("wish.no_star");
    case pay::site::WishNotFound:  return _("wish.not_found");
    case pay::site::WishQuota:     return _("wish.quota");
    case pay::site::WishTooDeep:   return _("wish.too_deep");
    case pay::site::WishBadText:   return _("wish.bad_text");
    case pay::site::WishBusy:      return _("wish.busy");
    case pay::site::WishQueued:    return _("wish.queued");
    default:                       return _("wish.failed");
    }
}

}  // namespace

void renderAboutWishSection() {
    pay::site::WishSnapshot w = pay::site::wishSnapshot();

    const ImVec4 bg = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];
    const bool darkBg = (bg.x + bg.y + bg.z) * (1.0f / 3.0f) < 0.5f;   // 暗主题判定（底色均亮度 < 0.5）

    // 首次显示且从未同步成功时自动拉取一次：星数同步本随更新检查事件触发，但非安装
    // 布局无更新区块（#10362）→ 无事件通道；查看愿望树即有同步意图（每进程仅一次）。
    static bool s_syncKick = false;
    if (!w.ok && !w.busy && !s_syncKick) {
        s_syncKick = true;
        pay::site::fetchSummaryAsync();
    }

    ImGui::Dummy(ImVec2(0, 6));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 4));

    // 类别默认折叠（Once 只设首帧，用户可展开）；星紧跟标题文字右侧间隔 50px（风主指示：不做右边界对齐）
    ImGui::SetNextItemOpen(false, ImGuiCond_Once);
    const bool open = ImGui::CollapsingHeader(_("wish.title"));
    {
        const float fs = ImGui::GetFontSize();
        const float r = fs * 0.46f;
        const std::string cnt = std::to_string((int)w.stars);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float cntW = fs * 0.55f * (float)cnt.size();
        const ImVec2 mn = ImGui::GetItemRectMin(), mx = ImGui::GetItemRectMax();
        const float cy = mn.y + (mx.y - mn.y) * 0.5f;
        const float labelX = mn.x + ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x;
        const float textEnd = labelX + ImGui::CalcTextSize(_("wish.title")).x;
        const float sx = textEnd + dpi(50.0f);   // 星左缘（与文字右端间隔 50px）
        const ImVec2 rectMin(textEnd + dpi(50.0f) - fs * 0.2f, mn.y);
        const ImVec2 rectMax(sx + r * 2.0f + fs * 0.3f + cntW, mx.y);
        drawStar(dl, ImVec2(sx + r, cy), r);
        dl->AddText(ImVec2(sx + r * 2.0f + fs * 0.3f, cy - fs * 0.5f),
                    ImGui::GetColorU32(wishDimCol()), cnt.c_str());
        // 点击星数（星形+数字区域）同步星数与最新愿望（#14031 风主令）：走 wish GET
        // 通道（响应携带最新 stars），不受 summary 日配额本地拦截影响；周限内静默
        // 生效、超限静默忽略（busy 时不触发）——不弹任何次数提示。
        if (ImGui::IsMouseHoveringRect(rectMin, rectMax)) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (!w.busy && pay::site::wishMoreAllowed() && ImGui::IsMouseClicked(0))
                pay::site::wishPullMoreAsync();
            // #14101 风主令：星数或已消耗数不为 0 时 hover 提示来源构成
            // “分享★n，付费★m，已消耗☆t”（★实心/☆空心愿望星矢量图标，仅计数标记）
            const bool srcKnown = w.starShare >= 0 && w.starPay >= 0 && w.starSpent >= 0;
            if (srcKnown && (w.stars > 0 || w.starSpent > 0)) {
                ImGui::BeginTooltip();
                starsTipSeg(_("wish.star_share"), w.starShare, false);
                ImGui::SameLine(0, 0);
                ImGui::TextUnformatted(_("wish.stars_sep"));
                starsTipSeg(_("wish.star_pay"), w.starPay, false);
                ImGui::SameLine(0, 0);
                ImGui::TextUnformatted(_("wish.stars_sep"));
                starsTipSeg(_("wish.star_spent"), w.starSpent, true);
                if (w.stars < kPauseStars) {   // 不足5颗仍附获取途径提示（风主指示）
                    ImGui::Separator();
                    uiTip("%s", _("wish.tip_gain"));
                }
                ImGui::EndTooltip();
            } else if (w.stars < kPauseStars) {
                uiTip("%s", _("wish.tip_gain"));   // 不足5颗：提示获取途径（风主指示）
            }
        }
    }
    if (!open) return;

    // （星暂停计费横幅已按风主指示移除；暂停机制本身不变，见 pay_core 计费折算）

    // ---- 根分支「新愿望」按钮（消耗一颗星，新愿望拥有一颗星） ----
    // #14011 风主令：无星不再禁用（禁用态 hover 提示无法显示）——按钮恒可用、hover 照常
    // 显示消耗说明；无星点击不展开编辑器，只弹 toast 提示获取途径。
    ImGui::BeginDisabled(w.busy);
    if (ImGui::Button(_("wish.new"))) {
        if (w.stars == 0) {
            g_viewer.showToast(_("wish.no_star_toast"));
        } else {
            g_comp.parentId = 0;
            g_comp.buf.clear();
            g_comp.truncNotice = false;
        }
    }
    if (ImGui::IsItemHovered())   // hover 提示（风主令：发布新愿望消耗说明）
        uiTip("%s", _("wish.tip_new_root"));
    ImGui::EndDisabled();

    // ---- 节点组织：窗口内根分支按分支星总数降序；子分支同规则 ----
    std::map<int64_t, std::vector<const pay::site::WishNode*>> kids;
    std::vector<const pay::site::WishNode*> roots;
    for (const auto& n : w.nodes) {
        if (n.parent == 0) {
            if (n.inWindow) roots.push_back(&n);
        } else {
            kids[n.parent].push_back(&n);
        }
    }
    auto byRank = [](const pay::site::WishNode* a, const pay::site::WishNode* b) {
        if (a->branch != b->branch) return a->branch > b->branch;
        return a->id < b->id;
    };
    std::sort(roots.begin(), roots.end(), byRank);
    for (auto& kv : kids) std::sort(kv.second.begin(), kv.second.end(), byRank);

    // ---- 文本编辑器（#13856 风主令：分支愿望编辑器行内展开于被点击愿望下方；
    // 新愿望(parentId==0)仍在区块底部；缓冲按 capacity 增长，超出 2048 字节才截断提示） ----
    auto renderComposer = [&]() {
        ImGui::Dummy(ImVec2(0, 4));
        if (g_comp.buf.capacity() < pay::site::kWishTextMaxBytes + 1)
            g_comp.buf.reserve(pay::site::kWishTextMaxBytes + 1);
        ImGui::InputTextMultiline("##wishText", g_comp.buf.data(), g_comp.buf.capacity(),
                                  ImVec2(-1, dpi(90.0f)),
                                  ImGuiInputTextFlags_CallbackResize, wishResizeCb, &g_comp.buf);
        const size_t removed = pay::site::wishTruncateUtf8(g_comp.buf);
        g_comp.truncNotice = removed > 0;   // #13860：回到限额内即自动消失（不再粘滞）
        if (g_comp.truncNotice)
            ImGui::TextColored(ImVec4(0.90f, 0.62f, 0.20f, 1.0f), "%s", _("wish.truncated"));

        ImGui::BeginDisabled(w.busy || w.stars == 0 || g_comp.buf.size() < kMinPublishBytes);
        if (ImGui::Button(_("wish.publish"))) {
            pay::site::WishAction a = g_comp.parentId == 0 ? pay::site::WishPublish
                                                           : pay::site::WishSplit;
            pay::site::wishPerformAsync(a, g_comp.parentId, g_comp.buf);
            g_comp.parentId = -1;
            g_comp.buf.clear();
            g_comp.truncNotice = false;
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered()) {
            if (w.stars == 0) uiTip("%s", _("wish.no_star"));
            else if (g_comp.buf.size() < kMinPublishBytes)
                uiTip("%s", _("wish.bad_text"));
        }
        ImGui::SameLine();
        if (ImGui::Button(_("wish.cancel"))) {
            g_comp.parentId = -1;
            g_comp.buf.clear();
            g_comp.truncNotice = false;
        }
    };

    if (roots.empty()) {
        wishTextDim(_("wish.empty"));
    } else {
        // 递归渲染：极淡行底色按行序轮换（区分相邻愿望）；子分支按层缩进（#13880：树状连线已删）
        // 文本 + 右侧（矢量星+own、支持、反对、分支愿望）
        int rowIdx = 0;
        std::function<void(const pay::site::WishNode*, int)> renderNode =
            [&](const pay::site::WishNode* n, int depth) {
                ImGui::Indent(depth > 0 ? dpi(kIndent) : 0.0f);
                ImGui::PushID((long long)n->id);

                const float fs = ImGui::GetFontSize();
                const ImVec2 org = ImGui::GetCursorScreenPos();
                const float avail = std::max(1.0f, ImGui::GetContentRegionAvail().x);
                const auto kit = kids.find(n->id);
                const bool hasKids = kit != kids.end();
                const bool collapsedNode = hasKids && g_collapsed[n->id];
                const long long seq = (long long)((n->id >> 8) & 0xFFFF);   // 行首序号=uid内 wish_seq
                const std::string seqDisp = std::to_string(seq) + ".";   // 序号显示含小数点（#13880）
                const float seqW = ImGui::CalcTextSize(seqDisp.c_str()).x +
                                   ImGui::GetStyle().ItemInnerSpacing.x;
                const bool hasTitle = !n->title.empty();   // 长愿望：列表只显示标题（#2810 风主令）
                const char* disp = hasTitle ? n->title.c_str() : n->text.c_str();
                const bool hasEn = !n->en.empty() && n->en != n->text;   // 有英文对照（非英文原文）
                const bool enRow = hasEn && !hasTitle;   // 短愿望对照译文独立占行（长愿望译文进详情浮层）
                // 底色通道回填（#13840）：通道1先渲染整行内容，EndGroup 实测包围盒后在通道0画
                // 底色+树状连线（通道0在内容之下）——折行数估算误差曾致译文超出底色
                ImDrawList* dl = ImGui::GetWindowDrawList();
                dl->ChannelsSplit(2);
                dl->ChannelsSetCurrent(1);
                ImGui::BeginGroup();
                bool rowItemHot = false;   // 本行交互项(折叠钮/标题/链接)是否被hover（#13876）
                if (hasKids) {   // 行首折叠/展开矢量图标（▸折叠 / ▾展开；默认全展开）
                    ImGui::PushID((int)(n->id ^ 0x5D17B));
                    const float ts = fs * 0.5f;
                    if (ImGui::InvisibleButton("tog", ImVec2(ts + dpi(4.0f), fs)))
                        g_collapsed[n->id] = !g_collapsed[n->id];
                    if (ImGui::IsItemHovered()) rowItemHot = true;
                    ImDrawList* dlB = ImGui::GetWindowDrawList();
                    const ImVec2 a(ImGui::GetItemRectMin().x + dpi(2.0f),
                                   ImGui::GetItemRectMin().y + (fs - ts) * 0.5f);
                    const ImU32 tri = ImGui::GetColorU32(wishDimCol());
                    if (collapsedNode) {   // ▸ 右指
                        dlB->AddTriangleFilled(a, ImVec2(a.x, a.y + ts),
                                               ImVec2(a.x + ts, a.y + ts * 0.5f), tri);
                    } else {               // ▾ 下指
                        dlB->AddTriangleFilled(a, ImVec2(a.x + ts, a.y),
                                               ImVec2(a.x + ts * 0.5f, a.y + ts), tri);
                    }
                    ImGui::PopID();
                    ImGui::SameLine();
                }
                    ImGui::TextColored(wishDimCol(), "%lld.", seq);   // 行首愿望序号（#13880：数字后加小数点）
                ImGui::SameLine();
                if (hasTitle) {   // 长愿望标题：点击行内展开/收起完整文本（#13853 风主令）
                    ImGui::TextColored(getAccentColor(), "%s", disp);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        rowItemHot = true;
                    }
                    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                        g_detailId = (g_detailId == n->id) ? -1 : n->id;
                        g_detailOpenFrame = ImGui::GetFrameCount();
                    }
                } else {
                    ImGui::TextWrapped("%s", disp);
                }
                ImGui::SameLine();
                starCount(n->own, n->sup, n->neg);   // 矢量星+该愿望拥有星数（emoji 字形缺失故手绘）
                ImGui::SameLine();
                {   // 进展（天蓝高亮，风主令）：多PR序号链接（进度高在前；hover简述；点击打开）；无PR显示状态词
                    const auto stText = [](int st) {
                        return st == 1 ? _("wish.st_eval") : st == 2 ? _("wish.st_reject")
                             : st == 3 ? _("wish.st_dev") : _("wish.st_talk");
                    };
                    if (n->prs.empty()) {
                        std::string stLine = stText(n->status);
                        if (n->status == 3 && n->progress >= 0)
                            stLine += " " + std::to_string(n->progress) + "%";
                        ImGui::TextColored(kSkyBlue, "%s", stLine.c_str());
                    } else {
                        ImGui::TextColored(kSkyBlue, "%s", _("wish.progress_label"));
                        for (const auto& p : n->prs) {
                            ImGui::SameLine();
                            ImGui::TextColored(kSkyBlue, "%d", p.num);
                            if (ImGui::IsItemHovered()) {
                                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                                std::string tip = stText(p.st);
                                if (p.st == 3 && p.pg >= 0)
                                    tip += " " + std::to_string(p.pg) + "%";
                                uiTip("%s", tip.c_str());
                            }
                            if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                                std::wstring url(p.url.size() + 1, L'\0');
                                int wl = MultiByteToWideChar(CP_UTF8, 0, p.url.c_str(),
                                                             (int)p.url.size(), url.data(),
                                                             (int)url.size());
                                if (wl > 0) {
                                    url.resize((size_t)wl);
                                    ShellExecuteW(nullptr, L"open", url.c_str(),
                                                  nullptr, nullptr, SW_SHOWNORMAL);
                                }
                            }
                        }
                    }
                }

                // 动作超链接：支持绿/反对红/分支强调色（#13840 风主令：替代按钮形式，行高即字高）
                if (enRow)   // 译文行与中文行间隔 1px：行距在行末项 ItemSize 时生效，须先压后排
                    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                                        ImVec2(ImGui::GetStyle().ItemSpacing.x, dpi(1.0f)));
                ImGui::SameLine();
                // #14011：无星不禁用（hover 提示照常显示原文案），点击无星只弹 toast
                if (actionLink(_("wish.support"), kSupGreen, !w.busy,
                               _("wish.tip_cost"), &rowItemHot)) {
                    if (w.stars == 0)
                        g_viewer.showToast(_("wish.no_star_toast"));
                    else
                        pay::site::wishPerformAsync(pay::site::WishSupport, n->id, "");
                }
                ImGui::SameLine();
                if (actionLink(_("wish.negate"), kNegRed, !w.busy,
                               _("wish.tip_negate"), &rowItemHot)) {   // #13958：反对提示含返还说明
                    if (w.stars == 0)
                        g_viewer.showToast(_("wish.no_star_toast"));
                    else
                        pay::site::wishPerformAsync(pay::site::WishNegate, n->id, "");
                }
                ImGui::SameLine();
                if (actionLink(_("wish.child_new"), getAccentColor(), !w.busy,
                               _("wish.tip_new_child"), &rowItemHot)) {
                    if (w.stars == 0) {
                        g_viewer.showToast(_("wish.no_star_toast"));
                    } else {
                        g_comp.parentId = n->id;
                        g_comp.buf.clear();
                        g_comp.truncNotice = false;
                    }
                }

                if (enRow) {   // 英文对照行：与中文文本列对齐、自动折行不超底色、行间隔1px（#13840）
                    ImGui::Dummy(ImVec2(seqW, 0));   // 与中文（序号之后）左对齐
                    ImGui::SameLine();
                    ImGui::PopStyleVar();   // 译文行之后恢复默认行距（子行/兄弟行间距不变）
                     ImGui::PushTextWrapPos(ImGui::GetCursorPos().x +
                                            std::max(1.0f, avail - seqW));
                     wishTextDim(n->en.c_str());
                     ImGui::PopTextWrapPos();
                }

                ImGui::EndGroup();
                const float rowBottom = ImGui::GetItemRectMax().y;   // 整行实际底部（含译文）
                dl->ChannelsSetCurrent(0);
                dl->AddRectFilled(org, ImVec2(org.x + avail, rowBottom),
                                  ImGui::ColorConvertFloat4ToU32(tintFor(rowIdx++ % 3, darkBg)));
                dl->ChannelsMerge();

                // 点击整行底色区域非按钮区 → 切换折叠/展开（#13876 风主令；同▸/▾图标单级切换）
                if (hasKids && !rowItemHot &&
                    ImGui::IsMouseHoveringRect(org, ImVec2(org.x + avail, rowBottom)) &&
                    ImGui::IsMouseClicked(ImGuiMouseButton_Left))
                    g_collapsed[n->id] = !g_collapsed[n->id];

                // 右键菜单：整行底色区域任意位置右键均可弹出（#13872 风主令；菜单项沿12:15令）
                if (ImGui::IsMouseHoveringRect(org, ImVec2(org.x + avail, rowBottom)) &&
                    ImGui::IsMouseClicked(ImGuiMouseButton_Right))
                    ImGui::OpenPopup("wishctx");
                if (ImGui::BeginPopup("wishctx")) {
                    if (ImGui::MenuItem(_("wish.ctx_collapse"))) g_collapsed[n->id] = true;
                    if (ImGui::MenuItem(_("wish.ctx_expand"))) expandSubtree(kids, n->id);
                    if (ImGui::MenuItem(_("wish.ctx_copy")))
                        ImGui::SetClipboardText(n->text.c_str());
                    if (ImGui::MenuItem(_("wish.ctx_copy_branch"))) {
                        std::string bt;
                        branchText(bt, kids, n, 0);
                        ImGui::SetClipboardText(bt.c_str());
                    }
                    ImGui::EndPopup();
                }

                // 详情/编辑器等行内附加区自上而下排布（#13880：树状连线已按风主令删除）
                if (g_detailId == n->id) {
                    // 行内详情框：完整原文+英文对照（#13853：点击框外收起）
                    const float pad = dpi(8.0f);
                    ImDrawList* dlD = ImGui::GetWindowDrawList();
                    dlD->ChannelsSplit(2);
                    dlD->ChannelsSetCurrent(1);
                    const ImVec2 bOrg = ImGui::GetCursorScreenPos();
                    ImGui::Dummy(ImVec2(0, dpi(6.0f)));            // 框内上边距
                    ImGui::Indent(pad);
                    ImGui::PushTextWrapPos(ImGui::GetCursorPos().x +
                                           std::max(1.0f, avail - pad * 2.0f));
                    ImGui::TextWrapped("%s", n->text.c_str());     // 完整原文（不截断）
                    if (hasEn) {
                        ImGui::Dummy(ImVec2(0, 3));
                        wishTextDim(n->en.c_str());  // + 英文对照
                    }
                    ImGui::PopTextWrapPos();
                    ImGui::Unindent(pad);
                    ImGui::Dummy(ImVec2(0, dpi(6.0f)));            // 框内下边距
                    g_detailRectMin = bOrg;
                    g_detailRectMax = ImVec2(bOrg.x + avail, ImGui::GetCursorScreenPos().y);
                    dlD->ChannelsSetCurrent(0);
                    dlD->AddRectFilled(g_detailRectMin, g_detailRectMax,
                                       ImGui::GetColorU32(ImGuiCol_FrameBg), dpi(3.0f));
                    dlD->AddRect(g_detailRectMin, g_detailRectMax,
                                 ImGui::GetColorU32(ImGuiCol_Border), dpi(3.0f), dpi(1.0f));
                    dlD->ChannelsMerge();
                }
                if (g_comp.parentId == n->id) {   // 行内编辑器：展开于被点击愿望下方（#13856）
                    renderComposer();
                }
                if (hasKids && !collapsedNode) {   // 折叠时隐藏整个子树（风主12:15令）
                    if (depth + 1 >= kMaxDepth) {
                        wishTextDim(_("wish.deeper"));
                    } else {
                        for (const auto* c : kit->second) renderNode(c, depth + 1);
                    }
                }
                ImGui::PopID();
                ImGui::Unindent(depth > 0 ? dpi(kIndent) : 0.0f);
            };
        for (const auto* r : roots) renderNode(r, 0);
        // 点击详情框外部 → 收起（#13853）；展开当帧不判（点击即展开的那次点击不算外部点击）
        if (g_detailId != -1 && g_detailOpenFrame != ImGui::GetFrameCount() &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
            !ImGui::IsMouseHoveringRect(g_detailRectMin, g_detailRectMax))
            g_detailId = -1;
    }

    if (g_comp.parentId == 0) renderComposer();   // 新愿望：底部编辑器

    // ---- 动作/同步反馈 ----
    // #13958：服务端 notice（反对垃圾已返还+奖励 / 审查拒绝返还上限提示）就地文字展示，
    // 勿 toast/弹窗（风主令）。动作成功+notice=正面（绿，反对垃圾返还）；rejected+notice
    // 与其余错误同红色通道。notice 优先于本地文案，无 notice 维持原有展示。
    if (w.busy) {
        wishTextDim(_("wish.busy"));
    } else if (!w.lastNotice.empty()) {
        const ImVec4 c = w.lastCode == pay::site::WishOK
                             ? kSupGreen
                             : ImVec4(0.90f, 0.30f, 0.30f, 1.0f);
        ImGui::TextColored(c, "%s", w.lastNotice.c_str());
    } else if (w.lastCode != pay::site::WishOK) {
        ImGui::TextColored(ImVec4(0.90f, 0.30f, 0.30f, 1.0f), "%s", resultMsg(w.lastCode));
    }

    // ---- 底部单一按钮：有未拉取分支→"显示更多"可拉取（周限 10 次，本地只读门控）；服务器无更多愿望→"更多…"禁用呈现 ----
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::BeginDisabled(w.busy || !w.more || !pay::site::wishMoreAllowed());
    if (w.more) {
        if (ImGui::Button(_("wish.more")))
            pay::site::wishPullMoreAsync();
    } else {
        ImGui::Button(_("wish.refresh"));   // "更多…"：无更多愿望时禁用呈现（风主指示），无 hover 提示
    }
    ImGui::EndDisabled();
}

}  // namespace wish
