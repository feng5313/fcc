// ============================================================================
// llm_ui.cpp — AI助手交互窗口(ImGui)
//
// 布局: 状态栏 / 事件历史区(滚动+流式实时) / 接口配置折叠区 / 输入区
// (Ctrl+Enter发送) / 停止·清空按钮。
// 配置修改 → llm::applyConfig(g_config + settingsSave 持久化)。
// ============================================================================
#include "llm_ui.h"

#include <cstring>
#include <string>

#include <imgui.h>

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
bool g_follow = true;          // 历史区自动滚底(用户向上滚动时暂停)
int g_lastTotal = -1;          // 事件总数变化 → 强制滚底

// 配置编辑缓冲(首次展开折叠区时从 g_config 加载)
bool g_cfgLoaded = false;
char g_cfgUrl[512] = "";
char g_cfgModel[256] = "";
char g_cfgKey[256] = "";
bool g_cfgVision = true;
bool g_cfgReasoning = false;
int g_cfgMaxSteps = 16;
int g_cfgMaxTokens = 4096;

ImVec4 evColor(const std::string& type) {
    if (type == "user") return ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
    if (type == "assistant") return ImVec4(0.55f, 1.0f, 0.55f, 1.0f);
    if (type == "tool_call") return ImVec4(0.55f, 0.75f, 1.0f, 1.0f);
    if (type == "tool_result") return ImVec4(0.65f, 0.65f, 0.65f, 1.0f);
    if (type == "status") return ImVec4(1.0f, 0.85f, 0.3f, 1.0f);
    return ImVec4(1.0f, 0.45f, 0.45f, 1.0f);   // error
}

void loadCfgBuffers() {
    snprintf(g_cfgUrl, sizeof(g_cfgUrl), "%s", g_config.llmApiUrl.c_str());
    snprintf(g_cfgModel, sizeof(g_cfgModel), "%s", g_config.llmModel.c_str());
    snprintf(g_cfgKey, sizeof(g_cfgKey), "%s", g_config.llmApiKey.c_str());
    g_cfgVision = g_config.llmVision;
    g_cfgReasoning = g_config.llmReasoning;
    g_cfgMaxSteps = g_config.llmMaxSteps;
    g_cfgMaxTokens = g_config.llmMaxTokens;
    g_cfgLoaded = true;
}

} // namespace

// ── 开关 ────────────────────────────────────────────────────────────────────
void setChatWindowOpen(bool open) {
    if (open && !g_open) {
        // 开窗确保 debug-server(screenshot工具走渲染抓帧+远程调试可用) + 日志
        if (!debugServerRunning()) {
            setDebugEnabled(true);
            int want = Env::instance().debugServerPort > 0
                           ? Env::instance().debugServerPort : 8620;
            int got = debugServerStart(want);
            if (got > 0) {
                Env::instance().debugServerPort = got;
                g_viewer.showToast("debug-server: http://127.0.0.1:" +
                                       std::to_string(got), 4.0);
            }
        }
        if (!g_cfgLoaded) loadCfgBuffers();
    }
    g_open = open;
    g_viewer.needsUpdate = true;
}

void toggleChatWindow() { setChatWindowOpen(!g_open); }
bool isChatWindowOpen() { return g_open; }

// ── 窗口渲染 ────────────────────────────────────────────────────────────────
void renderChatWindow() {
    if (!g_open) return;

    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowSize(ImVec2(560, 660), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(
        ImVec2(io.DisplaySize.x - 590, io.DisplaySize.y * 0.10f),
        ImGuiCond_FirstUseEver);
    bool open = g_open;
    if (!ImGui::Begin(_("AI助手"), &open)) {
        g_open = open;
        ImGui::End();
        return;
    }

    json st = getStatus();
    std::string state = st.value("state", "idle");
    bool running = state == "running";

    // ── 状态栏 ──
    {
        const char* stateStr = _("状态");
        std::string line = std::string(stateStr) + ": " + state;
        if (running)
            line += "  " + std::to_string(st.value("step", 0)) + "/" +
                    std::to_string(st.value("max_steps", 0));
        long long ms = st.value("elapsed_ms", (long long)0);
        line += "  " + std::to_string(ms / 1000) + "s";
        std::string lt = st.value("last_tool", "");
        if (!lt.empty()) line += "  " + lt;
        std::string le = st.value("last_error", "");
        ImVec4 c = running ? ImVec4(0.55f, 1.0f, 0.55f, 1.0f)
                           : (state == "error" ? ImVec4(1.0f, 0.45f, 0.45f, 1.0f)
                                               : ImVec4(0.8f, 0.8f, 0.8f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, c);
        ImGui::TextUnformatted(line.c_str());
        ImGui::PopStyleColor();
        if (!le.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.45f, 0.45f, 1.0f));
            ImGui::TextWrapped("%s: %s", _("错误"), le.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::Separator();
    }

    // ── 事件历史区 ──
    // 预留高度: 输入区(~96) + 配置折叠头(~28) + 按钮组
    float reserve = 96 + 30 + (ImGui::GetStyle().ItemSpacing.y * 4);
    if (ImGui::BeginChild("##events", ImVec2(0, -reserve), true)) {
        int total = 0;
        auto evs = eventsSnapshot(0, &total);
        for (const auto& e : evs) {
            ImGui::PushStyleColor(ImGuiCol_Text, evColor(e.type));
            ImGui::TextDisabled("%s", e.time.c_str());
            ImGui::SameLine();
            const char* tag = e.type == "user"        ? "[我]"
                              : e.type == "assistant" ? "[AI]"
                              : e.type == "tool_call" ? "[调用]"
                              : e.type == "tool_result" ? "[结果]"
                                                        : "[信息]";
            ImGui::TextUnformatted(tag);
            ImGui::SameLine();
            ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x);
            ImGui::TextUnformatted(e.text.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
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
        // 自动滚底: 事件数变化或流式进行中(用户手动上滚则暂停跟随)
        float maxY = ImGui::GetScrollMaxY();
        if (ImGui::GetScrollY() < maxY - 60) g_follow = false;
        if (total != g_lastTotal) {
            g_lastTotal = total;
            g_follow = true;
        }
        if (g_follow || running)
            ImGui::SetScrollY(ImGui::GetScrollMaxY() + 100);
        if (!running && !stream.empty() && !g_follow) {
            // 流结束回落到跟随
            g_follow = true;
        }
    }
    ImGui::EndChild();

    ImGui::Spacing();

    // ── 接口配置折叠区 ──
    if (ImGui::CollapsingHeader(_("接口配置"))) {
        if (!g_cfgLoaded) loadCfgBuffers();
        ImGui::InputText(_("接口地址"), g_cfgUrl, sizeof(g_cfgUrl));
        ImGui::InputText(_("模型"), g_cfgModel, sizeof(g_cfgModel));
        ImGui::InputText(_("API密钥"), g_cfgKey, sizeof(g_cfgKey),
                         ImGuiInputTextFlags_Password);
        ImGui::Checkbox(_("视觉(截图)"), &g_cfgVision);
        ImGui::SameLine();
        ImGui::Checkbox(_("思考模式"), &g_cfgReasoning);
        ImGui::DragInt(_("最大步数"), &g_cfgMaxSteps, 1, 1, 64);
        ImGui::DragInt(_("单次Token上限"), &g_cfgMaxTokens, 64, 256, 65536);
        if (ImGui::Button(_("保存并应用"), ImVec2(120, 0))) {
            json cfg;
            cfg["url"] = g_cfgUrl;
            cfg["model"] = g_cfgModel;
            cfg["api_key"] = g_cfgKey;
            cfg["vision"] = g_cfgVision;
            cfg["reasoning"] = g_cfgReasoning;
            cfg["max_steps"] = g_cfgMaxSteps;
            cfg["max_tokens"] = g_cfgMaxTokens;
            applyConfig(cfg);
            g_viewer.showToast(_("配置已保存"));
        }
        ImGui::Separator();
    }

    // ── 输入区 ──
    bool send = false;
    ImGui::PushStyleColor(ImGuiCol_Text, running ? ImVec4(0.6f, 0.6f, 0.6f, 1)
                                                 : ImVec4(1, 1, 1, 1));
    ImGui::InputTextMultiline(
        "##llm_input", g_input, sizeof(g_input), ImVec2(-96, 72),
        running ? ImGuiInputTextFlags_ReadOnly
                : ImGuiInputTextFlags_None);
    // Ctrl+Enter发送(该imgui版无CtrlEnterReturnsTrue flag, 手动chord检测)
    if (!running && ImGui::IsItemFocused() &&
        ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Enter))
        send = true;
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::BeginGroup();
    if (running) {
        if (ImGui::Button(_("停止"), ImVec2(84, 34))) stopChat();
    } else {
        if (ImGui::Button(_("发送"), ImVec2(84, 34)) && g_input[0]) send = true;
    }
    if (ImGui::Button(_("清空"), ImVec2(84, 30))) {
        clearSession();
        g_lastTotal = 0;
    }
    ImGui::EndGroup();
    if (send && g_input[0] && !running) {
        startChat(g_input);
        g_input[0] = '\0';
        g_follow = true;
    }
    ImGui::TextDisabled("%s", _("Ctrl+Enter 发送"));

    g_open = open;
    ImGui::End();
}

} // namespace llm
