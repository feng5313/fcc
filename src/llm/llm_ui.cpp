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
#include "../keybind_system.h"  // consumesKey: BIND_MOD_*修饰键位(input_handler mods格式)
#include "../fcc_keycodes.h"    // consumesKey: GLFW键码(DX11自建/GL构建glfw3.h)
#include "stb_image.h"        // 事件缩略图PNG解码

#ifdef FCC_USE_DX11
extern "C" uint32_t dx11CreateTexture(const uint8_t* rgba, int w, int h);
extern "C" void* dx11GetTextureSRV(uint32_t handle);
extern "C" void dx11DestroyTexture(uint32_t handle);
#endif

#include "../config.h"
#include "../ui_tooltip.h"  // uiTip: 悬浮提示自动换行(#2829)
#include "../settings_ui.h"
#include "../debug_server.h"
#include "../env.h"
#include "../i18n.h"
#include "../log.h"
#include "../viewer.h"
#include "../ui_slider.h"  // 统一滑条控件(#2679): 微调步进=10幂 + 数值归整到步进倍数
#include "../panel_snap.h"  // psnap 统一面板吸附管理器 (#2603)
#include "llm_agent.h"

using nlohmann::json;

namespace llm {
namespace {

bool g_open = false;
char g_input[4096] = "";

// ── 提示词历史(最新在前/去重/上限64): 上键弹列表/上下选择/Tab或点击替换 ──
// 持久化于 g_config.llmPromptHistory(fcc.json llm.prompt_history)
static std::vector<std::string>& hist() { return g_config.llmPromptHistory; }
std::string g_inputBackup;        // 输入框文本帧末快照(历史列表Del恢复用)
bool g_histOpen = false;         // 历史列表浮窗开
int g_histSel = 0;              // 选中项索引(-1=无预选)
bool g_inputClearReq = false;   // 发送后清空输入框(经callback执行)
std::string g_inputReplace;     // 历史选中替换输入框内容(经callback执行)
bool g_cursorFirstLine = true;  // 光标在首行(上键弹历史的前提; 多行编辑时光标
                                // 在>1行则上键归光标移动, 不弹列表)
bool g_cursorAtEnd = true;      // 光标在文本末尾(Del删历史项前提, 对齐webui)
int g_progEditFrame = -1;       // 程序性清空/替换执行帧号(该帧豁免自动弹出)
// ── 过滤视图(对齐peng webui历史列表): 输入文本分词过滤+高亮 ──
std::vector<int> g_histFiltered;        // 过滤后hist()索引(最新在前)
std::vector<std::string> g_filterTerms; // 过滤词(小写)
bool g_filterOr = false;                // true=词间OR(|分组), false=AND(空格分词)

// ASCII小写化(UTF-8多字节>127原样保留, 中文按原文精确匹配)
static std::string asciiLower(const std::string& s) {
    std::string r = s;
    for (char& c : r)
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return r;
}

// 过滤词解析(对齐webui parseSearchTerms): 无'|'时空格分词全AND;
// 含'|'时各组内词全部作为OR候选
static void parseFilterTerms(const std::string& text) {
    g_filterTerms.clear();
    g_filterOr = text.find('|') != std::string::npos;
    std::string cur;
    auto push = [&] {
        if (!cur.empty()) { g_filterTerms.push_back(asciiLower(cur)); cur.clear(); }
    };
    for (char c : text) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '|') push();
        else cur += c;
    }
    push();
}

// 重算过滤视图: 大小写不敏感包含匹配; 无过滤词=全部(索引直通)
static void refilterHistory() {
    g_histFiltered.clear();
    for (int i = 0; i < (int)hist().size(); i++) {
        if (g_filterTerms.empty()) { g_histFiltered.push_back(i); continue; }
        std::string lc = asciiLower(hist()[i]);
        if (g_filterOr) {
            for (const auto& t : g_filterTerms)
                if (lc.find(t) != std::string::npos) {
                    g_histFiltered.push_back(i); break;
                }
        } else {
            bool all = true;
            for (const auto& t : g_filterTerms)
                if (lc.find(t) == std::string::npos) { all = false; break; }
            if (all) g_histFiltered.push_back(i);
        }
    }
}

// 高亮渲染单行: 匹配词段黄色/其余默认(选中态提亮), 逐段AddText精确排布
static void renderHistItemText(const ImVec2& pos, const std::string& s,
                               bool sel) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImU32 colBase = ImGui::GetColorU32(sel ? ImGuiCol_Text : ImGuiCol_Text);
    ImU32 colHit = ImGui::GetColorU32(ImGuiCol_PlotHistogramHovered);  // 高亮
    if (sel) colHit = IM_COL32(255, 230, 120, 255);   // 选中项高亮亮黄
    float x = pos.x;
    float y = pos.y;
    size_t i = 0;
    while (i < s.size()) {
        size_t best = std::string::npos, bestLen = 0;
        for (const auto& t : g_filterTerms) {
            if (t.empty()) continue;
            size_t p = asciiLower(s.substr(i)).find(t);   // 简洁优先(≤120字符/行)
            if (p != std::string::npos && (best == std::string::npos || p < best)) {
                best = p; bestLen = t.size();
            }
        }
        if (best == std::string::npos) {
            dl->AddText(ImVec2(x, y), colBase, s.c_str() + i);
            break;
        }
        if (best > 0) {   // 匹配前普通段
            std::string seg = s.substr(i, best);
            dl->AddText(ImVec2(x, y), colBase, seg.c_str());
            x += ImGui::CalcTextSize(seg.c_str(), nullptr, false).x;
        }
        std::string hit = s.substr(i + best, bestLen);   // 匹配段高亮
        dl->AddText(ImVec2(x, y), colHit, hit.c_str());
        x += ImGui::CalcTextSize(hit.c_str(), nullptr, false).x;
        i += best + bestLen;
    }
}

void pushHistory(const std::string& s) {
    std::string t = s;
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r' ||
                          t.back() == ' ' || t.back() == '\t'))
        t.pop_back();   // 去尾空白(回车插入的\n)保证去重一致性
    if (t.empty()) return;
    hist().erase(std::remove(hist().begin(), hist().end(), t), hist().end());
    hist().insert(hist().begin(), std::move(t));
    if (hist().size() > 64) hist().resize(64);
    settingsSave();   // 置脏持久化(settingsTick合并写fcc.json)
}

// InputText程序化编辑(ImGui官方途径): 激活态下外部直接改buf会被内部
// TextA状态回写还原(ImGui 1.92 InputTextEx末尾strcmp守卫), 清空/替换
// 必须经callback的DeleteChars/InsertChars同步内部状态。
int inputEditCallback(ImGuiInputTextCallbackData* d) {
    if (g_inputClearReq) {
        g_inputClearReq = false;
        if (d->BufTextLen > 0) d->DeleteChars(0, d->BufTextLen);
        g_progEditFrame = ImGui::GetFrameCount();   // 程序修改帧: 豁免自动弹出
    } else if (!g_inputReplace.empty()) {
        std::string s;
        s.swap(g_inputReplace);
        if (d->BufTextLen > 0) d->DeleteChars(0, d->BufTextLen);
        if (!s.empty()) d->InsertChars(0, s.c_str());
        g_progEditFrame = ImGui::GetFrameCount();   // 程序修改帧: 豁免自动弹出
    }
    g_cursorFirstLine = true;
    for (int i = 0; i < d->CursorPos && i < d->BufTextLen; i++)
        if (d->Buf[i] == '\n') { g_cursorFirstLine = false; break; }
    g_cursorAtEnd = d->CursorPos >= d->BufTextLen;  // Del删历史项前提
    return 0;
}

// 配置编辑缓冲(首次开窗从 g_config 加载; 修改即应用)
bool g_cfgLoaded = false;
char g_cfgUrl[512] = "";
char g_cfgModel[256] = "";
char g_cfgKey[256] = "";
bool g_cfgVision = true;
bool g_cfgReasoning = false;
int g_cfgMaxTokens = 30000;
bool g_cfgToolFile = true, g_cfgToolWeb = true, g_cfgToolCmd = true;

bool g_inputFocused = false;     // 对话输入框激活态(供input_handler透传守卫)
bool g_focusInput = false;       // 开窗请求: 下帧输入框自动聚焦(一次)

// 富模式右键菜单目标快照(右键时刻值拷贝, 防事件列表变化悬垂)
bool g_richCtxValid = false;     // 右键时鼠标在某事件上
bool g_richCtxImg = false;       // 目标是缩略图(否则事件文本)
bool g_richCtxStream = false;    // 目标是流式文本
std::string g_richCtxText;       // 目标文本内容
std::string g_richCtxB64;        // 目标缩略图b64 PNG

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

// PNG b64 → 系统剪贴板(CF_DIBV5+CF_DIB+PNG三格式, 兼容位图粘贴与透明度)
bool copyPngB64ToClipboard(const std::string& b64Png) {
#ifdef _WIN32
    std::vector<uint8_t> png;
    if (!b64DecodeTo(b64Png, png)) return false;
    int w = 0, h = 0, n = 0;
    stbi_uc* px = stbi_load_from_memory(png.data(), (int)png.size(), &w, &h,
                                        &n, 4);
    if (!px || w <= 0 || h <= 0) {
        if (px) stbi_image_free(px);
        return false;
    }
    // RGBA→BGRA(自上而下, bV5Height为正=bottom-up故取负)
    const size_t pxBytes = (size_t)w * h * 4;
    std::vector<uint8_t> bgra(pxBytes);
    for (size_t i = 0; i < pxBytes; i += 4) {
        bgra[i] = px[i + 2];
        bgra[i + 1] = px[i + 1];
        bgra[i + 2] = px[i];
        bgra[i + 3] = px[i + 3];
    }
    stbi_image_free(px);
    // DIBV5头 + 像素 / DIB头(BITMAPINFOHEADER) + 像素
    BITMAPV5HEADER v5{};
    v5.bV5Size = sizeof(v5);
    v5.bV5Width = w;
    v5.bV5Height = -h;   // 负=自上而下
    v5.bV5Planes = 1;
    v5.bV5BitCount = 32;
    v5.bV5Compression = BI_BITFIELDS;
    v5.bV5RedMask = 0x00FF0000;
    v5.bV5GreenMask = 0x0000FF00;
    v5.bV5BlueMask = 0x000000FF;
    v5.bV5AlphaMask = 0xFF000000;
    v5.bV5CSType = LCS_sRGB;
    v5.bV5Intent = LCS_GM_IMAGES;
    v5.bV5SizeImage = (DWORD)pxBytes;
    bool ok = false;
    if (OpenClipboard(nullptr)) {
        EmptyClipboard();
        // CF_DIBV5
        HGLOBAL gv5 = GlobalAlloc(GMEM_MOVEABLE, sizeof(v5) + pxBytes);
        if (gv5) {
            uint8_t* dst = (uint8_t*)GlobalLock(gv5);
            if (dst) {
                memcpy(dst, &v5, sizeof(v5));
                memcpy(dst + sizeof(v5), bgra.data(), pxBytes);
                GlobalUnlock(gv5);
                SetClipboardData(CF_DIBV5, gv5) ? ok = true : GlobalFree(gv5);
            } else
                GlobalFree(gv5);
        }
        // CF_DIB(老应用兼容: BITMAPINFOHEADER+像素)
        BITMAPINFOHEADER bi{};
        bi.biSize = sizeof(bi);
        bi.biWidth = w;
        bi.biHeight = -h;
        bi.biPlanes = 1;
        bi.biBitCount = 32;
        bi.biCompression = BI_RGB;
        bi.biSizeImage = (DWORD)pxBytes;
        HGLOBAL gdib = GlobalAlloc(GMEM_MOVEABLE, sizeof(bi) + pxBytes);
        if (gdib) {
            uint8_t* dst = (uint8_t*)GlobalLock(gdib);
            if (dst) {
                memcpy(dst, &bi, sizeof(bi));
                memcpy(dst + sizeof(bi), bgra.data(), pxBytes);
                GlobalUnlock(gdib);
                SetClipboardData(CF_DIB, gdib);
            } else
                GlobalFree(gdib);
        }
        // PNG format(透明度无损, 支持的应用优先取)
        UINT pngFmt = RegisterClipboardFormatA("PNG");
        if (pngFmt) {
            HGLOBAL gp = GlobalAlloc(GMEM_MOVEABLE, png.size());
            if (gp) {
                uint8_t* dst = (uint8_t*)GlobalLock(gp);
                if (dst) {
                    memcpy(dst, png.data(), png.size());
                    GlobalUnlock(gp);
                    SetClipboardData(pngFmt, gp);
                } else
                    GlobalFree(gp);
            }
        }
        CloseClipboard();
    }
    return ok;
#else
    (void)b64Png;
    return false;
#endif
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
            // 缩略图: 等比缩放, 长宽均不超过256
            const float kMaxThumb = 256.0f;
            float scale = 1.0f;
            if (it->second.w > 0 && it->second.h > 0)
                scale = std::min(1.0f, std::min(kMaxThumb / (float)it->second.w,
                                                kMaxThumb / (float)it->second.h));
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
        g_focusInput = true;   // 开窗: 下帧输入框自动聚焦(直接打字)
    }
    g_open = open;
    g_viewer.needsUpdate = true;
}

void toggleChatWindow() {
    setChatWindowOpen(!g_open);
    dbgPrint("[AI助手] 切换: %s\n", g_open ? "打开" : "隐藏");
}
bool isChatWindowOpen() { return g_open; }

// AI助手对话输入框是否持有键盘焦点(含running只读态)
bool isInputFocused() { return g_open && g_inputFocused; }

// 窗口(含子窗)是否持有键盘焦点(每帧由renderChatWindow刷新; Esc消费判定)
bool g_winFocused = false;

// input_handler透传判定(#2794): 面板是否消费该按键。
// 仅面板自身处理的按键返回true; 其余(Ctrl+I切换面板/F5/F11等面板
// 不处理的热键)返回false → 投射给全局keybind主流程。
// mods=BIND_MOD位格式(同getCurrentMods: CTRL=1 SHIFT=2 ALT=4)
bool consumesKey(int glfwKey, int mods) {
    if (!g_open) return false;
    // 键盘焦点不在AI窗口(含子窗): 不拦截(含Esc, 归主流程)
    if (!(g_inputFocused || g_winFocused)) return false;
    // Esc由窗口消费: 历史列表开→关列表; 否则隐藏窗口(保留会话)
    if (glfwKey == GLFW_KEY_ESCAPE) return true;
    // 窗口聚焦但无文本输入控件激活(焦点在按钮/滚动区等): 面板不处理
    // 其余按键 → 全透传。WantCaptureKeyboard=任意输入控件ActiveId≠0
    // (覆盖聊天输入框/API密钥框等)
    if (!(g_inputFocused || ImGui::GetIO().WantCaptureKeyboard)) return false;
    // ── 文本输入态: 打字/编辑/导航/历史键控归面板 ──
    // 修饰键位=BIND_MOD格式(input_handler输入层事实标准, 非GLFW位序)
    bool ctrl  = mods & BIND_MOD_CTRL;
    bool alt   = mods & BIND_MOD_ALT;
    if (!ctrl && !alt) {
        // Shift+键=大写字符/选区扩展, 仍属打字
        switch (glfwKey) {
        // 字符键(打字; 数字小键盘经WM_CHAR同样入框)
        case GLFW_KEY_A: case GLFW_KEY_B: case GLFW_KEY_C:
        case GLFW_KEY_D: case GLFW_KEY_E: case GLFW_KEY_F:
        case GLFW_KEY_G: case GLFW_KEY_H: case GLFW_KEY_I:
        case GLFW_KEY_J: case GLFW_KEY_K: case GLFW_KEY_L:
        case GLFW_KEY_M: case GLFW_KEY_N: case GLFW_KEY_O:
        case GLFW_KEY_P: case GLFW_KEY_Q: case GLFW_KEY_R:
        case GLFW_KEY_S: case GLFW_KEY_T: case GLFW_KEY_U:
        case GLFW_KEY_V: case GLFW_KEY_W: case GLFW_KEY_X:
        case GLFW_KEY_Y: case GLFW_KEY_Z:
        case GLFW_KEY_0: case GLFW_KEY_1: case GLFW_KEY_2:
        case GLFW_KEY_3: case GLFW_KEY_4: case GLFW_KEY_5:
        case GLFW_KEY_6: case GLFW_KEY_7: case GLFW_KEY_8:
        case GLFW_KEY_9: case GLFW_KEY_SPACE:
        case GLFW_KEY_APOSTROPHE: case GLFW_KEY_COMMA:
        case GLFW_KEY_MINUS: case GLFW_KEY_PERIOD: case GLFW_KEY_SLASH:
        case GLFW_KEY_SEMICOLON: case GLFW_KEY_EQUAL:
        case GLFW_KEY_LEFT_BRACKET: case GLFW_KEY_RIGHT_BRACKET:
        case GLFW_KEY_BACKSLASH: case GLFW_KEY_GRAVE_ACCENT:
        case GLFW_KEY_KP_0: case GLFW_KEY_KP_1: case GLFW_KEY_KP_2:
        case GLFW_KEY_KP_3: case GLFW_KEY_KP_4: case GLFW_KEY_KP_5:
        case GLFW_KEY_KP_6: case GLFW_KEY_KP_7: case GLFW_KEY_KP_8:
        case GLFW_KEY_KP_9: case GLFW_KEY_KP_DECIMAL:
        case GLFW_KEY_KP_DIVIDE: case GLFW_KEY_KP_MULTIPLY:
        case GLFW_KEY_KP_SUBTRACT: case GLFW_KEY_KP_ADD:
        case GLFW_KEY_KP_EQUAL:
        // 编辑/导航(回车发送/上下键历史键控/光标移动/翻页)
        case GLFW_KEY_ENTER: case GLFW_KEY_KP_ENTER: case GLFW_KEY_TAB:
        case GLFW_KEY_BACKSPACE: case GLFW_KEY_DELETE:
        case GLFW_KEY_LEFT: case GLFW_KEY_RIGHT:
        case GLFW_KEY_UP: case GLFW_KEY_DOWN:
        case GLFW_KEY_HOME: case GLFW_KEY_END:
        case GLFW_KEY_PAGE_UP: case GLFW_KEY_PAGE_DOWN:
        case GLFW_KEY_INSERT:
            return true;
        default:
            return false;   // F1-F12等: 输入框不处理 → 透传主流程
        }
    }
    // Ctrl组合: 仅ImGui输入框标准编辑快捷键归面板,
    // 其余(Ctrl+I/F5等热键)透传主流程
    if (ctrl && !alt) {
        switch (glfwKey) {
        case GLFW_KEY_A:   // Ctrl+A全选
        case GLFW_KEY_C:   // Ctrl+C复制
        case GLFW_KEY_V:   // Ctrl+V粘贴
        case GLFW_KEY_X:   // Ctrl+X剪切
        case GLFW_KEY_Z:   // Ctrl+Z撤销
        case GLFW_KEY_Y:   // Ctrl+Y重做
        case GLFW_KEY_ENTER:     // Ctrl+Enter发送
        case GLFW_KEY_KP_ENTER:
        case GLFW_KEY_BACKSPACE: // Ctrl+Backspace删词
        case GLFW_KEY_DELETE:    // Ctrl+Delete向后删词
        case GLFW_KEY_LEFT:      // Ctrl+Left/Right词跳转
        case GLFW_KEY_RIGHT:
        case GLFW_KEY_HOME:      // Ctrl+Home/End文首/文末
        case GLFW_KEY_END:
        case GLFW_KEY_INSERT:    // Ctrl+Insert复制
            return true;
        default:
            return false;   // Ctrl+I/O/S等: 面板不处理 → 透传
        }
    }
    return false;   // Alt组合: 面板不处理 → 透传
}

// 会话清空联动: 事件index归零, 缩略图纹理与选择缓冲必须重置(防index错配)
static void resetEventVisuals() {
#ifdef FCC_USE_DX11
    for (auto& kv : g_thumbs)
        if (kv.second.tex) dx11DestroyTexture(kv.second.tex);
#endif
    g_thumbs.clear();
}

// ── 窗口渲染 ────────────────────────────────────────────────────────────────
// 统一面板吸附管理器 (#2603): X轴自由(图片下水平居中), Y轴默认吸附图片底缘
// (精确对齐, 间隙0), 拖近图片边缘磁吸/拖离解除/吸附后实时跟随。
static psnap::Ctx g_snapCtx;

void renderChatWindow() {
    if (!g_open) { psnap::close(g_snapCtx); return; }

    ImGuiIO& io = ImGui::GetIO();
    const float WIN_W = 600, WIN_H = 250; // 风主#12490: AI助手默认600x250
    ImGui::SetNextWindowSize(ImVec2(WIN_W, WIN_H), ImGuiCond_FirstUseEver);
    float qx, qy, qw, qh;
    g_viewer.displayQuadAABB(qx, qy, qw, qh);   // 图片实际显示AABB(含缩放/拖动)
    if (qw <= 0 || qh <= 0) {  // 无图/未加载: 回退屏幕中下
        qx = io.DisplaySize.x * 0.5f;
        qy = io.DisplaySize.y * 0.45f;
        qw = 0; qh = 0;
    }
    psnap::frame(g_snapCtx, {/*snapX*/ 0, /*snapY*/ 1,
                             /*freeX*/ qx + (qw - WIN_W) * 0.5f,
                             /*freeY*/ qy + qh,
                             /*estW*/ WIN_W, /*estH*/ WIN_H,
                             /*name*/ "llm"});
    ImGui::SetNextWindowBgAlpha(0.8f);
    bool open = g_open;
    if (!ImGui::Begin(_("AI助手"), &open)) {
        psnap::end(g_snapCtx);
        g_open = open;
        g_winFocused = false;
        g_histOpen = false;   // 窗口收起: 列表状态不残留到下次开窗
        ImGui::End();
        return;
    }

    // 键盘焦点在本窗口(输入框/任意控件): 供input_handler全键拦截判定
    g_winFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    // Esc: 历史列表开时只关列表; 否则隐藏窗口(会话内容/输入保留, 不清session)
    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        if (g_histOpen) {
            g_histOpen = false;
        } else {
            setChatWindowOpen(false);
            g_winFocused = false;
            g_histOpen = false;   // 关窗重置列表状态
            ImGui::End();
            return;
        }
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
        // Token滑条 (统一实现 uisl): < 按钮+滑条+> 按钮+右侧标签;
        // 步进1000(10^3), 落值归整为1000倍数; 长按重复;
        // 滑条释放(拖动结束)才落盘, 按钮点击即落盘
        {
            const int TOK_MN = 8000, TOK_MX = 60000, TOK_STEP = 1000;
            uisl::Opts o;
            o.step = (float)TOK_STEP;
            o.shown = _("最大输出");
            o.useItemWidth = false;
            uisl::Result r;
            uisl::sliderInt("tokmax", &g_cfgMaxTokens, TOK_MN, TOK_MX, o, &r);
            if (r.stepped || r.dragDone) cfgDirty = true;
        }
        // 任一配置项变更 → 立即应用+落盘(g_config+settingsSave持久化)
        // (勾选"思考"等重启回退bug: cfgDirty只置位无消费)
        if (cfgDirty) applyCfgBuffersNow();
        ImGui::Separator();
    }

    // ── 中部: 事件历史区(填充剩余空间, 底部预留固定控件高度) ──
    // 预留 = Spacing + 输入框高(72) + 状态行(单行含工作目录) + 下边距
    float reserve = ImGui::GetStyle().ItemSpacing.y + 72 +
                    ImGui::GetTextLineHeight() + 12;
    if (ImGui::BeginChild("##events", ImVec2(0, -reserve), true)) {
        auto evs = eventsSnapshot(0, nullptr);
        // ── 富模式: 彩色事件 + 多模态截图缩略图 + 流式 ──
        // 渲染前记录用户滚动位置: 处于底部→跟随新内容; 上滚阅读→不打扰
        float maxYBefore = ImGui::GetScrollMaxY();
        bool wasBottom = ImGui::GetScrollY() >= maxYBefore - 60.0f;
        // 右键目标捕获(本帧hover: 事件文本/缩略图/流式文本)
        int hovIdx = -1;
            bool hovImg = false;
            const AgentEvent* hovEv = nullptr;
            const std::string* hovStream = nullptr;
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
                if (ImGui::IsItemHovered()) {   // 事件文本hover
                    hovIdx = e.index;
                    hovImg = false;
                    hovEv = &e;
                }
                if (!e.imageB64Png.empty()) {   // 多模态截图缩略图
                    drawEventThumb(e.index, e.imageB64Png);
                    if (ImGui::IsItemHovered()) {   // 缩略图hover(优先)
                        hovIdx = e.index;
                        hovImg = true;
                        hovEv = &e;
                        uiTip("%s", _("多模态截图(已发给模型)"));
                    }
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
                if (ImGui::IsItemHovered()) {
                    hovIdx = -2;   // 流式文本(非事件)
                    hovEv = nullptr;
                    hovImg = false;
                    hovStream = &stream;
                }
            }
            // 右键菜单: 复制(鼠标位置文本或缩略图) / 复制全部
            if (ImGui::IsWindowHovered() &&
                ImGui::IsMouseReleased(ImGuiMouseButton_Right) &&
                !ImGui::IsAnyItemActive()) {
                g_richCtxImg = hovImg;
                g_richCtxValid = hovIdx != -1;
                g_richCtxStream = hovIdx == -2;
                g_richCtxText =
                    hovStream ? *hovStream : (hovEv ? hovEv->text : "");
                g_richCtxB64 = (hovEv && hovImg) ? hovEv->imageB64Png : "";
                ImGui::OpenPopup("##llm_rich_ctx");
            }
            if (ImGui::BeginPopup("##llm_rich_ctx")) {
                const char* cpLabel =
                    g_richCtxImg ? _("复制(图像)")
                    : g_richCtxStream ? _("复制(文本)")
                                      : _("复制(文本)");
                if (ImGui::MenuItem(cpLabel, nullptr, false, g_richCtxValid ||
                                                           g_richCtxStream)) {
                    if (g_richCtxImg)
                        copyPngB64ToClipboard(g_richCtxB64);
                    else if (!g_richCtxText.empty())
                        ImGui::SetClipboardText(g_richCtxText.c_str());
                }
                bool hasAll = !evs.empty() || !stream.empty();
                if (ImGui::MenuItem(_("复制全部"), nullptr, false, hasAll)) {
                    std::string all;
                    for (const auto& e : evs)
                        all += e.time + " " + tagOf(e.type) + " " + e.text +
                               "\n\n";
                    if (!stream.empty()) all += stream;
                    if (!all.empty()) ImGui::SetClipboardText(all.c_str());
                }
                ImGui::EndPopup();
            }
            // 仅当用户位于底部时贴底跟随新内容(修复running/新事件强制弹底)
            if (wasBottom) ImGui::SetScrollY(ImGui::GetScrollMaxY() + 100.0f);
    }
    ImGui::EndChild();

    ImGui::Spacing();

    // ── 底部: 输入区+按钮(固定, 不随历史滚动) ──
    // Enter发送 / Shift+Enter换行(Multiline默认行为); 空框灰色占位提示
    bool send = false;
    // 开窗首帧: 键盘焦点给输入框(风主指示: 打开AI助手即可直接打字)
    if (g_focusInput) {
        ImGui::SetKeyboardFocusHere(0);
        g_focusInput = false;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
    // 运行中仍可输入(预编辑下一句); Enter发送由!running守卫, 不会误发
    // CallbackAlways: 程序化清空/替换(发送后清框/历史选中替换)在callback内
    // 执行 — 激活态外部改buf会被ImGui内部TextA状态回写还原(发送后输入框
    // 不清空bug根因)
    ImGui::InputTextMultiline("##llm_input", g_input, sizeof(g_input),
                              ImVec2(-96, 72), ImGuiInputTextFlags_CallbackAlways,
                              inputEditCallback);
    bool inputActive = ImGui::IsItemActive();
    ImVec2 inputRectMin = ImGui::GetItemRectMin();
    ImVec2 inputRectMax = ImGui::GetItemRectMax();
    // Enter发送(运行中亦可: startChat自动中止当前轮+接新指令) / Shift+Enter换行
    if (ImGui::IsItemFocused() &&
        (ImGui::IsKeyPressed(ImGuiKey_Enter) ||
         ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)) &&
        !ImGui::IsKeyDown(ImGuiMod_Shift))
        send = true;
    // ── 提示词历史显示/隐藏(对齐peng webui机制) ──
    // 行数(自动弹出限≤2行, 多行文本匹配无意义)
    int inputLines = 1;
    for (const char* p = g_input; *p; ++p)
        if (*p == '\n') inputLines++;
    bool inputEmpty = g_input[0] == '\0';
    // 自动弹出: 用户键入(非程序替换帧)使文本变化+非空+≤2行 → 弹出且无预选
    if (!g_histOpen && ImGui::IsItemFocused() && ImGui::IsItemEdited() &&
        ImGui::GetFrameCount() != g_progEditFrame && !inputEmpty &&
        inputLines <= 2 && !hist().empty()) {
        g_histOpen = true;
        g_histSel = -1;   // 无预选: 上键→最新, 下键→最老
    }
    // 自动关闭: 输入空/超2行(文本编辑态, 不再是查历史)
    if (g_histOpen && (inputEmpty || inputLines > 2)) g_histOpen = false;
    // 手动弹出: 上键+光标首行+≤2行(多行编辑上下键归光标移动)
    if (ImGui::IsItemFocused() && !g_histOpen && !hist().empty() &&
        inputLines <= 2 && ImGui::IsKeyPressed(ImGuiKey_UpArrow) &&
        g_cursorFirstLine) {
        g_histOpen = true;
        g_histSel = 0;   // 直选最新
    }
    // 过滤重算(输入文本分词; 64条×120字符≈μs级, 每帧直算无缓存失效问题)
    parseFilterTerms(std::string(g_input));
    refilterHistory();
    // 匹配为0: 关闭(有过滤词才可能; 无过滤词=历史空, 上方守卫已拦)
    if (g_histOpen && g_histFiltered.empty()) g_histOpen = false;
    // ── 历史键控: 循环导航/Tab替换/Del删除(对齐webui) ──
    if (g_histOpen && !g_histFiltered.empty()) {
        int N = (int)g_histFiltered.size();
        if (g_histSel >= N) g_histSel = -1;   // 过滤集缩小: 回无预选
        if (ImGui::IsKeyPressed(ImGuiKey_Tab)) {
            if (g_histSel >= 0)   // 选中项替换输入框; 无选中=仅收起列表
                g_inputReplace = hist()[g_histFiltered[g_histSel]];
            g_histOpen = false;
            g_focusInput = true;   // Tab会移走输入框焦点, 回焦输入框
        } else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
            // 循环: 无预选→最新(0); 0→最老(N-1); 其余-1
            g_histSel = (g_histSel <= 0) ? ((g_histSel == -1) ? 0 : N - 1)
                                         : g_histSel - 1;
        } else if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
            // 循环: 无预选→最老(N-1); N-1→最新(0); 其余+1
            g_histSel = (g_histSel == -1) ? N - 1 : (g_histSel + 1) % N;
        } else if (ImGui::IsKeyPressed(ImGuiKey_Delete) && g_histSel >= 0 &&
                   g_cursorAtEnd) {
            // 删除选中历史项并持久化(仅光标在文本末尾, 对齐webui; 末尾处
            // widget的Del本无字符可删, 快照恢复仅为选区等边缘case兜底)
            hist().erase(hist().begin() + g_histFiltered[g_histSel]);
            if (hist().empty()) {
                g_histOpen = false;
                g_histSel = -1;
            } else {
                refilterHistory();   // 重算过滤集(选中项已变索引)
                if (g_histFiltered.empty()) {
                    g_histOpen = false;
                    g_histSel = -1;
                } else {
                    if (g_histSel >= (int)g_histFiltered.size())
                        g_histSel = (int)g_histFiltered.size() - 1;
                }
            }
            g_inputReplace = g_inputBackup;   // 兜底恢复(widget消费Del时)
            settingsSave();
        } else if (!inputActive) {
            g_histOpen = false;   // 输入框失焦(点击他处/Tab移焦)即关列表
        }
    }
    // 非激活态兜底: 直接改buf安全(激活态必须经callback, 见InputText注释)
    if (g_inputClearReq && !inputActive) {
        g_input[0] = '\0';
        g_inputClearReq = false;
    }
    if (!g_inputReplace.empty() && !inputActive) {
        snprintf(g_input, sizeof(g_input), "%s", g_inputReplace.c_str());
        g_inputReplace.clear();
    }
    g_inputFocused = ImGui::IsItemFocused();   // 透传守卫: 含running只读态
    // 帧末快照(Del恢复源): 待处理清空/替换时跳过, 避免快照到中间态
    if (g_inputReplace.empty() && !g_inputClearReq) g_inputBackup = g_input;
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
        if (ImGui::Button(_("停止"), ImVec2(0, 34))) stopChat();
    } else {
        if (ImGui::Button(_("发送"), ImVec2(0, 34))) send = true;
    }
    if (ImGui::Button(_("新对话"), ImVec2(0, 30))) {
        clearSession();
        resetEventVisuals();
    }
    ImGui::EndGroup();
    if (send) {
        bool hasText = false;   // 纯空白(回车插入的\n/空格)不发送
        for (const char* p = g_input; *p; ++p) {
            if (*p != '\n' && *p != '\r' && *p != ' ' && *p != '\t') {
                hasText = true;
                break;
            }
        }
        if (hasText) {
            startChat(g_input);   // 运行中: 中止当前轮自动接新指令
            pushHistory(g_input);   // 记入提示词历史(最新在前/去重)
            g_inputClearReq = true; // 清空输入框(激活态经callback/否则兜底)
            g_histOpen = false;
        }
    }

    // ── 历史列表浮窗(输入框上方; 过滤视图+匹配高亮; 点击项=Tab同款替换) ──
    if (g_histOpen && !g_histFiltered.empty()) {
        const float fpY = ImGui::GetStyle().FramePadding.y;  // Selectable垂直内边距
        const float lineH = ImGui::GetTextLineHeight();      // 纯文本行高
        const float rowH = lineH + fpY * 2.0f;               // 单行Selectable高
        const float itemH = ImGui::GetTextLineHeightWithSpacing();
        const int kMaxRows = 8;
        int N = (int)g_histFiltered.size();
        int rows = N < kMaxRows ? N : kMaxRows;
        float listH = rows * rowH + (rows - 1) * ImGui::GetStyle().ItemSpacing.y;
        // footer: 匹配计数+操作提示(对齐webui的计数提示与Tab气泡意图)
        char footer[128];
        if (g_filterTerms.empty())
            snprintf(footer, sizeof(footer), _("共%d条  Tab选用 Del删除 Esc关闭"), N);
        else
            snprintf(footer, sizeof(footer), _("匹配%d/%d条  Tab选用 Del删除 Esc关闭"),
                     N, (int)hist().size());
        float W = inputRectMax.x - inputRectMin.x;
        float H = listH + itemH + ImGui::GetStyle().WindowPadding.y * 2;
        ImVec2 pos(inputRectMin.x, inputRectMin.y - H - 4);
        if (pos.y < 8) pos.y = inputRectMax.y + 4;   // 上方放不下→输入框下方
        ImGui::SetNextWindowPos(pos);
        ImGui::SetNextWindowSize(ImVec2(W, H));
        ImGui::SetNextWindowBgAlpha(0.96f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f);
        // Tooltip标志=层1渲染(GetWindowDisplayLayer): 始终在所有普通窗口之上。
        // 否则焦点重排(FocusWindow→BringWindowToDisplayFront把AI助手主窗口移到
        // g.Windows末尾=渲染最上层)会把本弹窗压在主窗口输出区之下。
        // PopupBg补偿: Tooltip窗口背景取PopupBg, 压回WindowBg保持原观感
        ImGui::PushStyleColor(ImGuiCol_PopupBg,
                              ImGui::GetStyleColorVec4(ImGuiCol_WindowBg));
        if (ImGui::Begin("##llm_history", nullptr,
                         ImGuiWindowFlags_Tooltip |  // 层1置顶(见上注)
                             ImGuiWindowFlags_NoTitleBar |
                             ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoFocusOnAppearing |
                             ImGuiWindowFlags_NoScrollbar)) {
            // 项区(固定高度子区, 滚轮滚动可见项外条目; NoScrollbar仅隐藏条)
            if (ImGui::BeginChild("##hist_items", ImVec2(0, listH),
                                  ImGuiChildFlags_None,
                                  ImGuiWindowFlags_NoScrollbar)) {
                for (int i = 0; i < N; i++) {
                    std::string label = hist()[g_histFiltered[i]];
                    if (label.size() > 120) label = label.substr(0, 120) + "…";
                    for (char& c : label)  // 单行化显示(换行→空格)
                        if (c == '\n' || c == '\r') c = ' ';
                    bool sel = (i == g_histSel);
                    ImGui::PushID(i);
                    ImVec2 tp = ImGui::GetCursorScreenPos();  // 行左上角
                    if (ImGui::Selectable("##h", sel, 0,
                                          ImVec2(-FLT_MIN, rowH))) {  // 整行可点
                        g_inputReplace = hist()[g_histFiltered[i]];
                        g_histOpen = false;
                        g_focusInput = true;   // 点击移走焦点, 替换后回焦输入框
                    }
                    ImGui::PopID();
                    // overlay高亮文本(Selectable内标签位; 匹配词高亮黄)
                    renderHistItemText(ImVec2(tp.x + ImGui::GetStyle().ItemSpacing.x,
                                              tp.y + fpY),
                                       label, sel);
                    if (sel && !ImGui::IsItemVisible())
                        ImGui::SetScrollHereY();   // 键盘选中项滚动可见
                }
            }
            ImGui::EndChild();
            // footer(不可交互)
            ImGui::TextDisabled("%s", footer);
        }
        ImGui::End();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();   // PopupBg→WindowBg补偿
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
    psnap::end(g_snapCtx);
    ImGui::End();
}

} // namespace llm
