// ============================================================================
// llm_ui.cpp — AI助手交互窗口(ImGui)
//
// 布局(顶→底): 接口配置折叠区(修改即持久化应用) / 事件历史区(滚动+流式)
// / 固定底部: 输入区(Ctrl+Enter发送)+发送·停止·清空按钮 / 状态栏。
// 历史区用 BeginChild 限定高度 → 底部控件不受滚动影响。
// 配置修改 → llm::applyConfig(g_config + settingsSave 持久化)。
// ============================================================================
#include "llm_ui.h"

#include <algorithm>
#include <cfloat>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <shlobj.h>   // SHBrowseForFolderW(工作目录浏览)

#include <imgui.h>
#include "imgui_internal.h"   // GetInputTextState/ActivateItemByID(选择模式)
#include "stb_image.h"        // 事件缩略图PNG解码

#ifdef FCC_USE_DX11
extern "C" uint32_t dx11CreateTexture(const uint8_t* rgba, int w, int h);
extern "C" void* dx11GetTextureSRV(uint32_t handle);
extern "C" void dx11DestroyTexture(uint32_t handle);
#endif

#include "../config.h"
#include "../debug_server.h"
#include "../env.h"
#include "../i18n.h"
#include "../log.h"
#include "../viewer.h"
#include "llm_agent.h"

using nlohmann::json;

namespace llm {
namespace {

bool g_open = false;
char g_input[4096] = "";

// 配置编辑缓冲(首次开窗从 g_config 加载; 修改即应用)
bool g_cfgLoaded = false;
char g_cfgUrl[512] = "";
char g_cfgModel[256] = "";
char g_cfgKey[256] = "";
bool g_cfgVision = true;
bool g_cfgReasoning = false;
int g_cfgMaxTokens = 30000;
bool g_cfgToolFile = true, g_cfgToolWeb = true, g_cfgToolCmd = true;

// 选择文本模式(输出框ReadOnly multiline纯文本, 框选/Ctrl+C/右键复制)
bool g_selectMode = false;
std::string g_selBuf;            // 纯文本拼接缓冲
int g_selVer = -1;               // 版本(=事件总数, 变化重建)
bool g_selScrollArm = false;     // 滚底武装(版本变更下帧应用)
bool g_selAllPending = false;    // Ctrl+A/菜单全选延迟状态机
ImGuiID g_selTextId = 0;         // multiline item id
bool g_selFocused = false;       // 选择模式multiline激活态(供input_handler)

// 事件缩略图纹理缓存(eventIndex → texture; 上限16张LRU式淘汰)
struct ThumbTex {
    uint32_t tex = 0;
    int w = 0, h = 0;
};
std::map<int, ThumbTex> g_thumbs;

bool b64DecodeTo(const std::string& in, std::vector<uint8_t>& out) {
    static signed char rev[256];
    static bool revInit = [] {
        memset(rev, -1, sizeof(rev));
        int v = 0;
        for (int c = 'A'; c <= 'Z'; c++) rev[c] = (signed char)(v++);
        for (int c = 'a'; c <= 'z'; c++) rev[c] = (signed char)(v++);
        for (int c = '0'; c <= '9'; c++) rev[c] = (signed char)(v++);
        rev['+'] = 62;
        rev['/'] = 63;
        return true;
    }();
    (void)revInit;
    out.clear();
    out.reserve(in.size() * 3 / 4 + 4);
    unsigned acc = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=' || c == '\n' || c == '\r' || c == ' ') continue;
        int v = rev[(unsigned char)c];
        if (v < 0) return false;
        acc = (acc << 6) | (unsigned)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((uint8_t)((acc >> bits) & 0xFF));
        }
    }
    return !out.empty();
}

const char* tagOf(const std::string& type) {
    return type == "user"        ? _("[我]")
           : type == "assistant" ? _("[AI]")
           : type == "tool_call" ? _("[调用]")
           : type == "tool_result" ? _("[结果]")
                                 : _("[信息]");
}

// 渲染事件缩略图(b64 PNG→纹理, 懒建; 宽≤区域60%等比)
void drawEventThumb(int index, const std::string& b64) {
    auto it = g_thumbs.find(index);
    if (it == g_thumbs.end()) {
#ifdef FCC_USE_DX11
        std::vector<uint8_t> png;
        int w = 0, h = 0, n = 0;
        ThumbTex t;
        bool dec = b64DecodeTo(b64, png);
        stbi_uc* px = dec ? stbi_load_from_memory(png.data(),
                                                 (int)png.size(), &w, &h,
                                                 &n, 4)
                          : nullptr;
        bool gotPx = px != nullptr;
        if (px) {
            t.tex = dx11CreateTexture(px, w, h);
            t.w = w;
            t.h = h;
            stbi_image_free(px);
        }
        it = g_thumbs.emplace(index, t).first;
        // 淘汰: 缓存>16张删最旧(销毁纹理)
        while (g_thumbs.size() > 16) {
            auto old = g_thumbs.begin();
            if (old->second.tex) dx11DestroyTexture(old->second.tex);
            g_thumbs.erase(old);
        }
#else
        it = g_thumbs.emplace(index, ThumbTex{}).first;
#endif
    }
#ifdef FCC_USE_DX11
    if (it->second.tex) {
        void* srv = dx11GetTextureSRV(it->second.tex);
        if (srv) {
            float maxW = ImGui::GetContentRegionAvail().x * 0.6f;
            float scale = it->second.w > 0
                              ? std::min(1.0f, maxW / (float)it->second.w)
                              : 1.0f;
            ImGui::Image((ImTextureID)(intptr_t)srv,
                         ImVec2(it->second.w * scale, it->second.h * scale));
        }
    }
#endif
}

ImVec4 evColor(const std::string& type) {
    if (type == "user") return ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
    if (type == "assistant") return ImVec4(0.55f, 1.0f, 0.55f, 1.0f);
    if (type == "tool_call") return ImVec4(0.55f, 0.75f, 1.0f, 1.0f);
    if (type == "tool_result") return ImVec4(0.72f, 0.92f, 1.0f, 1.0f);
    if (type == "status") return ImVec4(1.0f, 0.85f, 0.3f, 1.0f);
    return ImVec4(1.0f, 0.45f, 0.45f, 1.0f);   // error
}

void loadCfgBuffers() {
    snprintf(g_cfgUrl, sizeof(g_cfgUrl), "%s", g_config.llmApiUrl.c_str());
    snprintf(g_cfgModel, sizeof(g_cfgModel), "%s", g_config.llmModel.c_str());
    snprintf(g_cfgKey, sizeof(g_cfgKey), "%s", g_config.llmApiKey.c_str());
    g_cfgVision = g_config.llmVision;
    g_cfgReasoning = g_config.llmReasoning;
    g_cfgMaxTokens = g_config.llmMaxTokens;
    g_cfgToolFile = g_config.llmToolFile;
    g_cfgToolWeb = g_config.llmToolWeb;
    g_cfgToolCmd = g_config.llmToolCmd;
    g_cfgLoaded = true;
}

// 配置缓冲 → applyConfig(g_config+settingsSave持久化)
void applyCfgBuffersNow() {
    json cfg;
    cfg["url"] = g_cfgUrl;
    cfg["model"] = g_cfgModel;
    cfg["api_key"] = g_cfgKey;
    cfg["vision"] = g_cfgVision;
    cfg["reasoning"] = g_cfgReasoning;
    cfg["max_tokens"] = g_cfgMaxTokens;
    cfg["tool_file"] = g_cfgToolFile;
    cfg["tool_web"] = g_cfgToolWeb;
    cfg["tool_cmd"] = g_cfgToolCmd;
    applyConfig(cfg);
    g_viewer.showToast(_("配置已保存"));
}

} // namespace

// ── 开关 ────────────────────────────────────────────────────────────────────
void setChatWindowOpen(bool open) {
    if (open && !g_open) {
        // 开窗确保 debug-server(screenshot工具走渲染抓帧+远程调试可用) + 日志
        // (端口信息显示在底部状态栏, 不弹toast)
        if (!debugServerRunning()) {
            setDebugEnabled(true);
            int want = Env::instance().debugServerPort > 0
                           ? Env::instance().debugServerPort : 8620;
            int got = debugServerStart(want);
            if (got > 0) Env::instance().debugServerPort = got;
        }
        if (!g_cfgLoaded) loadCfgBuffers();
    }
    g_open = open;
    g_viewer.needsUpdate = true;
}

void toggleChatWindow() { setChatWindowOpen(!g_open); }
bool isChatWindowOpen() { return g_open; }
bool isTextSelectFocused() { return g_open && g_selectMode && g_selFocused; }

// 会话清空联动: 事件index归零, 缩略图纹理与选择缓冲必须重置(防index错配)
static void resetEventVisuals() {
#ifdef FCC_USE_DX11
    for (auto& kv : g_thumbs)
        if (kv.second.tex) dx11DestroyTexture(kv.second.tex);
#endif
    g_thumbs.clear();
    g_selVer = -1;
    g_selBuf.clear();
}

// ── 窗口渲染 ────────────────────────────────────────────────────────────────
void renderChatWindow() {
    if (!g_open) return;

    ImGuiIO& io = ImGui::GetIO();
    // 首次位置: 图片下方水平居中, clamp不出屏幕; 背景半透明0.5
    const float WIN_W = 1000, WIN_H = 600;
    ImGui::SetNextWindowSize(ImVec2(WIN_W, WIN_H), ImGuiCond_FirstUseEver);
    float qx, qy, qw, qh;
    g_viewer.displayQuadAABB(qx, qy, qw, qh);   // 图片实际显示AABB(含缩放/拖动)
    if (qw <= 0 || qh <= 0) {  // 无图/未加载: 回退屏幕中下
        qx = io.DisplaySize.x * 0.5f;
        qy = io.DisplaySize.y * 0.45f;
        qw = 0; qh = 0;
    }
    float px = qx + (qw - WIN_W) * 0.5f;   // 与图片水平居中
    float py = qy + qh + 24;               // 图片下沿之下24px
    if (px + WIN_W > io.DisplaySize.x - 8) px = io.DisplaySize.x - 8 - WIN_W;
    if (px < 8) px = 8;
    if (py + WIN_H > io.DisplaySize.y - 8) py = io.DisplaySize.y - 8 - WIN_H;
    if (py < 8) py = 8;
    ImGui::SetNextWindowPos(ImVec2(px, py), ImGuiCond_Appearing);
    ImGui::SetNextWindowBgAlpha(0.8f);
    bool open = g_open;
    if (!ImGui::Begin(_("AI助手"), &open)) {
        g_open = open;
        ImGui::End();
        return;
    }

    json st = getStatus();
    std::string state = st.value("state", "idle");
    bool running = state == "running";

    // ── 顶部: 接口配置折叠区(修改即应用) ──
    if (ImGui::CollapsingHeader(_("接口配置"))) {
        if (!g_cfgLoaded) loadCfgBuffers();
        bool cfgDirty = false;
        ImGui::PushItemWidth(-120);
        ImGui::InputText(_("接口地址"), g_cfgUrl, sizeof(g_cfgUrl));
        if (ImGui::IsItemDeactivatedAfterEdit()) cfgDirty = true;
        ImGui::InputText(_("模型"), g_cfgModel, sizeof(g_cfgModel));
        if (ImGui::IsItemDeactivatedAfterEdit()) cfgDirty = true;
        ImGui::InputText(_("API密钥"), g_cfgKey, sizeof(g_cfgKey),
                         ImGuiInputTextFlags_Password);
        if (ImGui::IsItemDeactivatedAfterEdit()) cfgDirty = true;
        ImGui::PopItemWidth();
        // 全部勾选框一行(宽窗5个一行; 窄窗自动换行不溢出)
        auto cfgCheckbox = [&](const char* label, bool* v) {
            float w = ImGui::CalcTextSize(label).x +
                      ImGui::GetFrameHeight() + 20;
            if (ImGui::GetCursorPosX() + w <=
                ImGui::GetContentRegionMax().x)
                ImGui::SameLine();
            ImGui::Checkbox(label, v);
            if (ImGui::IsItemEdited()) cfgDirty = true;
        };
        ImGui::Checkbox(_("视觉"), &g_cfgVision);
        if (ImGui::IsItemEdited()) cfgDirty = true;
        cfgCheckbox(_("思考"), &g_cfgReasoning);
        cfgCheckbox(_("文件"), &g_cfgToolFile);
        cfgCheckbox(_("网页"), &g_cfgToolWeb);
        cfgCheckbox(_("命令"), &g_cfgToolCmd);
        // Token滑条: < 按钮+滑条+> 按钮+右侧标签(同设置/编辑器面板滑条布局);
        // 步进1000, 长按重复; 滑条释放(拖动结束)才落盘, 按钮点击即落盘
        {
            const int TOK_MN = 8000, TOK_MX = 60000, TOK_STEP = 1000;
            float btnW = ImGui::GetFrameHeight() * 0.7f;
            float lblW = ImGui::CalcTextSize(_("最大输出")).x +
                         ImGui::GetStyle().ItemSpacing.x;
            ImGui::PushID("tokmax");
            ImGui::PushButtonRepeat(true);
            if (ImGui::Button("<", {btnW, 0})) {
                g_cfgMaxTokens -= TOK_STEP;
                if (g_cfgMaxTokens < TOK_MN) g_cfgMaxTokens = TOK_MN;
                cfgDirty = true;
            }
            ImGui::PopButtonRepeat();
            ImGui::SameLine(0, 2);
            ImGui::SetNextItemWidth(std::max(
                ImGui::GetContentRegionAvail().x - btnW - lblW - 6.0f, 40.0f));
            ImGui::SliderInt("##s", &g_cfgMaxTokens, TOK_MN, TOK_MX);
            bool sliderDone = ImGui::IsItemDeactivatedAfterEdit();
            ImGui::SameLine(0, 2);
            ImGui::PushButtonRepeat(true);
            if (ImGui::Button(">", {btnW, 0})) {
                g_cfgMaxTokens += TOK_STEP;
                if (g_cfgMaxTokens > TOK_MX) g_cfgMaxTokens = TOK_MX;
                cfgDirty = true;
            }
            ImGui::PopButtonRepeat();
            ImGui::PopID();
            ImGui::SameLine();
            ImGui::TextUnformatted(_("最大输出"));
            if (sliderDone) cfgDirty = true;
        }
        ImGui::Separator();
    }

    // ── 中部: 事件历史区(填充剩余空间, 底部预留固定控件高度) ──
    // 预留 = Spacing + 输入框高(72) + 状态行(单行含工作目录) + 下边距
    float reserve = ImGui::GetStyle().ItemSpacing.y + 72 +
                    ImGui::GetTextLineHeight() + 12;
    if (ImGui::BeginChild("##events", ImVec2(0, -reserve), true)) {
        // 顶部: 视图切换(富文本=彩色+缩略图 / 选择文本=纯文本框选复制)
        if (ImGui::SmallButton(g_selectMode ? _("富文本视图") : _("选择文本")))
            g_selectMode = !g_selectMode;
        int total = 0;
        auto evs = eventsSnapshot(0, &total);
        if (g_selectMode) {
            // ── 选择模式: ReadOnly multiline(鼠标框选/Ctrl+C/右键复制全选) ──
            if (g_selVer != total) {
                g_selBuf.clear();
                for (const auto& e : evs)
                    g_selBuf += e.time + " " + tagOf(e.type) + " " + e.text +
                                "\n\n";
                g_selVer = total;
                g_selScrollArm = true;   // 武装下帧滚底(multiline子窗口)
            }
            // 滚底应用(热重载报错窗口同款时序: 下一帧ContentSize生效)
            if (g_selScrollArm && !ImGui::GetCurrentWindow()->SkipItems) {
                int nLines = 1;
                for (char c : g_selBuf)
                    if (c == '\n') nLines++;
                float lineH = ImGui::GetTextLineHeight();
                float textH = ImGui::GetContentRegionAvail().y -
                              ImGui::GetFrameHeight();
                float target =
                    std::max(0.0f, nLines * lineH + 8.0f - textH);
                ImGui::SetNextWindowScroll(ImVec2(-1.0f, target));
                g_selScrollArm = false;
            }
            float boxH = ImGui::GetContentRegionAvail().y;
            ImGui::InputTextMultiline(
                "##llm_sel_text",
                const_cast<char*>(g_selBuf.empty() ? "" : g_selBuf.c_str()),
                g_selBuf.size() + 1, ImVec2(-FLT_MIN, std::max(boxH, 60.0f)),
                ImGuiInputTextFlags_ReadOnly);
            g_selTextId = ImGui::GetItemID();
            g_selFocused = ImGui::GetActiveID() == g_selTextId;
            // 右键菜单: 复制/全选
            if (ImGui::BeginPopupContextItem("##llm_sel_ctx")) {
                if (ImGui::MenuItem(_("复制"), "Ctrl+C", false, true)) {
                    std::string cp = g_selBuf;
                    ImGuiInputTextState* ist =
                        ImGui::GetInputTextState(g_selTextId);
                    if (ist && ist->HasSelection()) {
                        int s0 = ist->GetSelectionStart(),
                            s1 = ist->GetSelectionEnd();
                        if (s0 > s1) std::swap(s0, s1);
                        if (s0 >= 0 && s1 <= (int)g_selBuf.size())
                            cp = g_selBuf.substr((size_t)s0,
                                                 (size_t)(s1 - s0));
                    }
                    if (!cp.empty()) ImGui::SetClipboardText(cp.c_str());
                }
                if (ImGui::MenuItem(_("全选"), "Ctrl+A", false, true)) {
                    ImGuiInputTextState* ist =
                        ImGui::GetInputTextState(g_selTextId);
                    if (ist && ImGui::GetActiveID() == g_selTextId)
                        ist->SelectAll();
                    else
                        g_selAllPending = true;
                }
                ImGui::EndPopup();
            }
            // 全选延迟状态机(未激活先激活, 下帧补SelectAll)
            if (g_selAllPending) {
                ImGuiInputTextState* ist =
                    ImGui::GetInputTextState(g_selTextId);
                if (ist && ImGui::GetActiveID() == g_selTextId) {
                    ist->SelectAll();
                    ist->CursorFollow = true;
                    g_selAllPending = false;
                } else {
                    ImGui::ActivateItemByID(g_selTextId);
                }
            }
        } else {
            g_selFocused = false;
            // ── 富模式: 彩色事件 + 多模态截图缩略图 + 流式 ──
            // 渲染前记录用户滚动位置: 处于底部→跟随新内容; 上滚阅读→不打扰
            float maxYBefore = ImGui::GetScrollMaxY();
            bool wasBottom = ImGui::GetScrollY() >= maxYBefore - 60.0f;
            for (const auto& e : evs) {
                ImGui::PushStyleColor(ImGuiCol_Text, evColor(e.type));
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      ImVec4(0.78f, 0.78f, 0.84f, 1.0f));
                ImGui::TextUnformatted(e.time.c_str());
                ImGui::PopStyleColor();
                ImGui::SameLine();
                ImGui::TextUnformatted(tagOf(e.type));
                ImGui::SameLine();
                ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x);
                ImGui::TextUnformatted(e.text.c_str());
                ImGui::PopTextWrapPos();
                ImGui::PopStyleColor();
                if (!e.imageB64Png.empty()) {   // 多模态截图缩略图
                    drawEventThumb(e.index, e.imageB64Png);
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s", _("多模态截图(已发给模型)"));
                }
                ImGui::Spacing();
            }
            // 流式文本实时显示
            std::string stream = streamingSnapshot();
            if (!stream.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      ImVec4(0.6f, 0.9f, 1.0f, 1.0f));
                ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x);
                ImGui::TextUnformatted(stream.c_str());
                ImGui::PopTextWrapPos();
                ImGui::PopStyleColor();
            }
            // 仅当用户位于底部时贴底跟随新内容(修复running/新事件强制弹底)
            if (wasBottom) ImGui::SetScrollY(ImGui::GetScrollMaxY() + 100.0f);
        }
    }
    ImGui::EndChild();

    ImGui::Spacing();

    // ── 底部: 输入区+按钮(固定, 不随历史滚动) ──
    // Enter发送 / Shift+Enter换行(Multiline默认行为); 空框灰色占位提示
    bool send = false;
    ImGui::PushStyleColor(ImGuiCol_Text, running ? ImVec4(0.6f, 0.6f, 0.6f, 1)
                                                 : ImVec4(1, 1, 1, 1));
    ImGui::InputTextMultiline(
        "##llm_input", g_input, sizeof(g_input), ImVec2(-96, 72),
        running ? ImGuiInputTextFlags_ReadOnly
                : ImGuiInputTextFlags_None);
    if (!running && ImGui::IsItemFocused() &&
        (ImGui::IsKeyPressed(ImGuiKey_Enter) ||
         ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)) &&
        !ImGui::IsKeyDown(ImGuiMod_Shift))
        send = true;
    if (g_input[0] == '\0') {   // 占位提示(输入框内左上, 灰色)
        ImVec2 rmin = ImGui::GetItemRectMin();
        ImGui::GetWindowDrawList()->AddText(
            ImVec2(rmin.x + 8, rmin.y + 6),
            ImGui::GetColorU32(ImGuiCol_TextDisabled),
            _("在此输入对话，回车 发送，Shift+回车 换行"));
    }
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::BeginGroup();
    if (running) {
        if (ImGui::Button(_("停止"), ImVec2(84, 34))) stopChat();
    } else {
        if (ImGui::Button(_("发送"), ImVec2(84, 34))) send = true;
    }
    if (ImGui::Button(_("新对话"), ImVec2(84, 30))) {
        clearSession();
        resetEventVisuals();
    }
    ImGui::EndGroup();
    if (send && !running) {
        bool hasText = false;   // 纯空白(回车插入的\n/空格)不发送
        for (const char* p = g_input; *p; ++p) {
            if (*p != '\n' && *p != '\r' && *p != ' ' && *p != '\t') {
                hasText = true;
                break;
            }
        }
        if (hasText) {
            startChat(g_input);
            g_input[0] = '\0';
        }
    }

    // ── 最底: 状态栏单行(状态词高亮色 + 步/时长/工具/debug地址 + 工作目录 + 浏览) ──
    ImVec4 stColor = ImVec4(0.75f, 0.75f, 0.75f, 1.0f);   // idle灰
    if (state == "running") stColor = ImVec4(0.55f, 1.0f, 0.55f, 1.0f);
    else if (state == "done") stColor = ImVec4(0.45f, 0.80f, 1.0f, 1.0f);
    else if (state == "error") stColor = ImVec4(1.0f, 0.40f, 0.40f, 1.0f);
    else if (state == "cancelled") stColor = ImVec4(1.0f, 0.85f, 0.30f, 1.0f);
    const char* stateName = state == "running"     ? _("运行中")
                            : state == "done"      ? _("完成")
                            : state == "error"     ? _("错误")
                            : state == "cancelled" ? _("已取消")
                                                   : _("空闲");
    auto seg = [](const std::string& s) {   // 默认色文本段+段间距
        ImGui::TextUnformatted(s.c_str());
        ImGui::SameLine(0, 12);
    };
    ImGui::TextUnformatted(_("状态"));
    ImGui::SameLine(0, 0);
    seg(":");
    ImGui::PushStyleColor(ImGuiCol_Text, stColor);
    ImGui::TextUnformatted(stateName);
    ImGui::PopStyleColor();
    ImGui::SameLine(0, 12);
    if (running) {
        int mx = st.value("max_steps", 0);
        int sp = st.value("step", 0);
        seg(mx < 99999999 ? std::to_string(sp) + "/" + std::to_string(mx)
                          : std::to_string(sp) + _("步"));
    }
    seg(std::to_string(st.value("elapsed_ms", (long long)0) / 1000) + "s");
    {
        std::string lt = st.value("last_tool", "");
        if (!lt.empty()) seg(lt);
    }
    seg(debugServerRunning() && Env::instance().debugServerPort > 0
            ? "http://127.0.0.1:" +
                  std::to_string(Env::instance().debugServerPort)
            : std::string("debug-server: off"));
    {
        // 工作目录(默认图片目录; 尾部50字符截断)
        std::string wd = st.value("work_dir", "");
        if (wd.empty()) wd = _("(图片目录)");
        std::string wdLine = std::string(_("工作目录")) + ": " + wd;
        if (wdLine.size() > 50) wdLine = "…" + wdLine.substr(wdLine.size() - 49);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.70f, 0.85f, 1.0f, 1.0f));
        ImGui::TextUnformatted(wdLine.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(_("浏览"))) {
#ifdef _WIN32
        BROWSEINFOW bi = {};
        bi.hwndOwner = nullptr;
        bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
        bi.lpszTitle = L"AI assistant work directory";
        // 默认定位当前工作目录 + 对话框置顶(BFFM_INITIALIZED; 模态期间局部缓冲有效)
        wchar_t wdW[MAX_PATH] = {};
        std::string wd0 = st.value("work_dir", "");
        if (!wd0.empty())
            MultiByteToWideChar(CP_UTF8, 0, wd0.c_str(), -1, wdW, MAX_PATH);
        bi.lpfn = [](HWND hwnd, UINT msg, LPARAM, LPARAM data) -> int {
            if (msg == BFFM_INITIALIZED) {
                SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
                SetForegroundWindow(hwnd);
                if (data) SendMessageW(hwnd, BFFM_SETSELECTIONW, TRUE, data);
            }
            return 0;
        };
        bi.lParam = (LPARAM)(wdW[0] ? wdW : nullptr);
        LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
        if (pidl) {
            wchar_t pathW[MAX_PATH];
            if (SHGetPathFromIDListW(pidl, pathW)) {
                int len = WideCharToMultiByte(CP_UTF8, 0, pathW, -1, nullptr,
                                              0, nullptr, nullptr);
                std::string s(len > 0 ? len - 1 : 0, '\0');
                if (len > 1)
                    WideCharToMultiByte(CP_UTF8, 0, pathW, -1, s.data(), len,
                                        nullptr, nullptr);
                json cfg;
                cfg["work_dir"] = s;
                applyConfig(cfg);   // 内部 settingsSave 持久化
            }
            CoTaskMemFree(pidl);
        }
#endif
    }

    g_open = open;
    ImGui::End();
}

} // namespace llm
