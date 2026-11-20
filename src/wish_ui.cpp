// =====================================================================================
// wish_ui.cpp — 关于页「愿望树」区块（#13745）：折叠默认关闭、⭐星数、四件套按钮、
// 2048 字节文本限制（截断并提示）、显示更多（后继排名 30 分支）。
// 网络与状态全在 pay::site；本文件只呈现。异步动作在 detach 线程执行（渲染线程不阻塞）。
// =====================================================================================
#include "wish_ui.h"

#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "imgui.h"
#include "i18n.h"
#include "pay/pay_core.h"    // wishPauseActive（星暂停计费提示）
#include "pay/pay_site.h"
#include "platform_win32.h"  // dpi()
#include "ui_theme.h"        // getAccentColor()

namespace wish {
namespace {

constexpr int kMaxDepth = 8;   // UI 递归渲染深度上限（服务端分支层深上限 16）

struct Composer {
    int64_t parentId = -1;   // -1=未激活；0=根分支；>0=该愿望下的子分支
    std::string buf;
    bool truncNotice = false;
};

Composer g_comp;

const char* resultMsg(pay::site::WishResult r) {
    switch (r) {
    case pay::site::WishRejected:  return _("wish.rejected");
    case pay::site::WishNoStar:    return _("wish.no_star");
    case pay::site::WishNotFound:  return _("wish.not_found");
    case pay::site::WishQuota:     return _("wish.quota");
    case pay::site::WishTooDeep:   return _("wish.too_deep");
    case pay::site::WishBadText:   return _("wish.bad_text");
    case pay::site::WishBusy:      return _("wish.busy");
    default:                       return _("wish.failed");
    }
}

}  // namespace

void renderAboutWishSection() {
    pay::site::WishSnapshot w = pay::site::wishSnapshot();

    ImGui::Dummy(ImVec2(0, 6));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 4));

    // 类别文字右侧显示当前拥有的愿望星数量（⭐5）；默认折叠（Once 只设首帧，用户可展开）
    const std::string head = std::string(_("wish.title")) + " \u2B50" + std::to_string((int)w.stars);
    ImGui::SetNextItemOpen(false, ImGuiCond_Once);
    const bool open = ImGui::CollapsingHeader(head.c_str());
    if (!open) return;

    if (pay::wishPauseActive())
        ImGui::TextColored(ImVec4(0.31f, 0.86f, 0.31f, 1.0f), "%s", _("wish.billing_paused"));

    ImGui::TextDisabled("%s", _("wish.hint"));

    // ---- 根分支「新愿望」按钮（消耗一颗星，新愿望拥有一颗星） ----
    ImGui::BeginDisabled(w.busy);
    if (ImGui::Button(_("wish.new"))) {
        g_comp.parentId = 0;
        g_comp.buf.clear();
        g_comp.truncNotice = false;
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", _("wish.tip_new_root"));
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

    if (roots.empty()) {
        ImGui::TextDisabled("%s", _("wish.empty"));
    } else {
        // 递归渲染：文本 + 右侧（⭐own、支持、否定、新愿望）
        std::function<void(const pay::site::WishNode*, int)> renderNode =
            [&](const pay::site::WishNode* n, int depth) {
                ImGui::Indent(dpi(12.0f * (depth > 0 ? 1 : 0)));
                ImGui::PushID((long long)n->id);

                ImGui::TextWrapped("%s", n->text.c_str());
                ImGui::SameLine();
                const std::string stars = std::string("\u2B50") + std::to_string(n->own);
                ImGui::TextDisabled("%s", stars.c_str());

                ImGui::SameLine();
                ImGui::BeginDisabled(w.busy);
                if (ImGui::Button(_("wish.support"))) {
                    pay::site::wishPerformAsync(pay::site::WishSupport, n->id, "");
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", _("wish.tip_support"));
                ImGui::SameLine();
                if (ImGui::Button(_("wish.negate"))) {
                    pay::site::wishPerformAsync(pay::site::WishNegate, n->id, "");
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", _("wish.tip_negate"));
                ImGui::SameLine();
                if (ImGui::Button(_("wish.child_new"))) {
                    g_comp.parentId = n->id;
                    g_comp.buf.clear();
                    g_comp.truncNotice = false;
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", _("wish.tip_new_child"));
                ImGui::EndDisabled();

                const auto it = kids.find(n->id);
                if (it != kids.end()) {
                    if (depth + 1 >= kMaxDepth) {
                        ImGui::TextDisabled("%s", _("wish.deeper"));
                    } else {
                        for (const auto* c : it->second) renderNode(c, depth + 1);
                    }
                }
                ImGui::PopID();
                ImGui::Unindent(dpi(12.0f * (depth > 0 ? 1 : 0)));
            };
        for (const auto* r : roots) renderNode(r, 0);
    }

    // ---- 文本编辑器（新愿望/子愿望；UI 直接限制 2048 字节，超出截断并提示） ----
    if (g_comp.parentId >= 0) {
        ImGui::Dummy(ImVec2(0, 4));
        ImGui::TextDisabled("%s", g_comp.parentId == 0 ? _("wish.compose_root")
                                                       : _("wish.compose_child"));
        ImGui::InputTextMultiline("##wishText", g_comp.buf.data(), g_comp.buf.size() + 1,
                                  ImVec2(-1, dpi(90.0f)));
        const size_t removed = pay::site::wishTruncateUtf8(g_comp.buf);
        if (removed) g_comp.truncNotice = true;
        if (g_comp.truncNotice)
            ImGui::TextColored(ImVec4(0.90f, 0.62f, 0.20f, 1.0f), "%s", _("wish.truncated"));

        ImGui::BeginDisabled(w.busy);
        if (ImGui::Button(_("wish.publish"))) {
            pay::site::WishAction a = g_comp.parentId == 0 ? pay::site::WishPublish
                                                           : pay::site::WishSplit;
            pay::site::wishPerformAsync(a, g_comp.parentId, g_comp.buf);
            g_comp.parentId = -1;
            g_comp.buf.clear();
            g_comp.truncNotice = false;
        }
        ImGui::SameLine();
        if (ImGui::Button(_("wish.cancel"))) {
            g_comp.parentId = -1;
            g_comp.buf.clear();
            g_comp.truncNotice = false;
        }
        ImGui::EndDisabled();
    }

    // ---- 动作/同步反馈 ----
    if (w.busy) {
        ImGui::TextDisabled("%s", _("wish.busy"));
    } else if (w.lastCode != pay::site::WishOK) {
        ImGui::TextColored(ImVec4(0.90f, 0.30f, 0.30f, 1.0f), "%s", resultMsg(w.lastCode));
    }

    // ---- 未拉取全部愿望：显示更多（后继排名 30 个分支） ----
    if (w.more) {
        ImGui::Dummy(ImVec2(0, 4));
        ImGui::BeginDisabled(w.busy);
        if (ImGui::Button(_("wish.more")))
            pay::site::wishPullMoreAsync();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", _("wish.tip_more"));
        ImGui::EndDisabled();
    }

    // ---- 手动刷新（服务器增量同步在更新检查时自动进行） ----
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::BeginDisabled(w.busy);
    if (ImGui::Button(_("wish.refresh")))
        pay::site::fetchSummaryAsync();
    ImGui::EndDisabled();
}

}  // namespace wish
