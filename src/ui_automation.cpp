// ============================================================================
// ui_automation.cpp — 通用 ImGui UI 自动化实现 (见 ui_automation.h 说明)
// 线程模型: RPC线程入队(锁) / 主线程 pumpEvents 发射+snapshotWindows 快照
//           / query 经 fcc::mainThreadSync 主线程读快照(无数据竞争)。
// ============================================================================
#include "ui_automation.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"
#include "imgui_internal.h"

#include "main_dispatch.h"  // fcc::mainThreadSync

namespace uia {
namespace {

// ── 注入事件脚本: pump 按帧偏移发射; base=注册后首个发射帧 ──
struct Ev {
    int frame = 0;        // 相对 base 的偏移
    int kind = 0;         // 0=move 1=button 2=key 3=text 4=wheel
    int a = 0;            // button(0..2) | ImGuiKey
    bool down = false;    // button/key: 按下/释放
    float x = 0, y = 0;   // move
    float wx = 0, wy = 0; // wheel delta(x=横,y=纵)
    std::string text;     // text(UTF-8)
};

struct Script {
    int base = 0;
    std::vector<Ev> evs;
    int lastFrame() const {
        int m = 0;
        for (const auto &e : evs) m = std::max(m, e.frame);
        return m;
    }
};

std::mutex g_mtx;
std::vector<Script> g_scripts;   // 注入队列(base升序追加)
int g_frame = 0;                 // 主线程帧计数(pump自增; 注册线程锁内读)

// 快照(仅主线程读写: snapshotWindows 写 / query mainThreadSync 读)
nlohmann::json g_windowsSnap = nlohmann::json::array();
nlohmann::json g_ioSnap = nlohmann::json::object();

// ── 键名映射(大小写不敏感; 文本字符用 {text} 注入) ──
struct KeyName { const char *n; ImGuiKey k; };
const KeyName kKeys[] = {
    {"tab", ImGuiKey_Tab}, {"enter", ImGuiKey_Enter}, {"return", ImGuiKey_Enter},
    {"esc", ImGuiKey_Escape}, {"escape", ImGuiKey_Escape},
    {"space", ImGuiKey_Space}, {"backspace", ImGuiKey_Backspace},
    {"delete", ImGuiKey_Delete}, {"del", ImGuiKey_Delete},
    {"insert", ImGuiKey_Insert}, {"home", ImGuiKey_Home}, {"end", ImGuiKey_End},
    {"pgup", ImGuiKey_PageUp}, {"pgdn", ImGuiKey_PageDown},
    {"left", ImGuiKey_LeftArrow}, {"right", ImGuiKey_RightArrow},
    {"up", ImGuiKey_UpArrow}, {"down", ImGuiKey_DownArrow},
    {"ctrl", ImGuiKey_LeftCtrl}, {"lctrl", ImGuiKey_LeftCtrl},
    {"rctrl", ImGuiKey_RightCtrl}, {"shift", ImGuiKey_LeftShift},
    {"lshift", ImGuiKey_LeftShift}, {"rshift", ImGuiKey_RightShift},
    {"alt", ImGuiKey_LeftAlt}, {"lalt", ImGuiKey_LeftAlt},
    {"ralt", ImGuiKey_RightAlt},
    {"a", ImGuiKey_A}, {"b", ImGuiKey_B}, {"c", ImGuiKey_C}, {"d", ImGuiKey_D},
    {"e", ImGuiKey_E}, {"f", ImGuiKey_F}, {"g", ImGuiKey_G}, {"h", ImGuiKey_H},
    {"i", ImGuiKey_I}, {"j", ImGuiKey_J}, {"k", ImGuiKey_K}, {"l", ImGuiKey_L},
    {"m", ImGuiKey_M}, {"n", ImGuiKey_N}, {"o", ImGuiKey_O}, {"p", ImGuiKey_P},
    {"q", ImGuiKey_Q}, {"r", ImGuiKey_R}, {"s", ImGuiKey_S}, {"t", ImGuiKey_T},
    {"u", ImGuiKey_U}, {"v", ImGuiKey_V}, {"w", ImGuiKey_W}, {"x", ImGuiKey_X},
    {"y", ImGuiKey_Y}, {"z", ImGuiKey_Z},
    {"0", ImGuiKey_0}, {"1", ImGuiKey_1}, {"2", ImGuiKey_2}, {"3", ImGuiKey_3},
    {"4", ImGuiKey_4}, {"5", ImGuiKey_5}, {"6", ImGuiKey_6}, {"7", ImGuiKey_7},
    {"8", ImGuiKey_8}, {"9", ImGuiKey_9},
    {"f1", ImGuiKey_F1}, {"f2", ImGuiKey_F2}, {"f3", ImGuiKey_F3},
    {"f4", ImGuiKey_F4}, {"f5", ImGuiKey_F5}, {"f6", ImGuiKey_F6},
    {"f7", ImGuiKey_F7}, {"f8", ImGuiKey_F8}, {"f9", ImGuiKey_F9},
    {"f10", ImGuiKey_F10}, {"f11", ImGuiKey_F11}, {"f12", ImGuiKey_F12},
    {"comma", ImGuiKey_Comma}, {"period", ImGuiKey_Period},
    {"minus", ImGuiKey_Minus}, {"equal", ImGuiKey_Equal},
    {"slash", ImGuiKey_Slash}, {"apostrophe", ImGuiKey_Apostrophe},
};
ImGuiKey parseKeyName(std::string tok) {
    for (auto &c : tok) c = (char)tolower((unsigned char)c);
    for (const auto &e : kKeys)
        if (tok == e.n) return e.k;
    return ImGuiKey_None;
}

// 入队辅助(锁内调用): 动作 → 事件序列追加到脚本, 返回占用帧数
int appendMove(Script &s, float x, float y) {
    s.evs.push_back({0, 0, 0, false, x, y, 0, 0, ""});
    return 1;
}
int appendClick(Script &s, float x, float y, int btn = 0) {
    // 帧0: move+down (hover判定与按下同帧, 真实鼠标同路径); 帧1: up
    s.evs.push_back({0, 0, 0, false, x, y, 0, 0, ""});
    s.evs.push_back({0, 1, btn, true});
    s.evs.push_back({1, 1, btn, false});
    return 2;
}
int appendKey(Script &s, const std::string &combo) {
    // 解析 "ctrl+shift+a": mods 先按, 主键后按; 释放反序, 帧间隔防粘连
    std::vector<ImGuiKey> mods, keys;
    size_t p = 0;
    int frames = 0;
    while (p <= combo.size()) {
        size_t q = combo.find('+', p);
        std::string tok = combo.substr(p, q == std::string::npos ? std::string::npos : q - p);
        ImGuiKey k = parseKeyName(tok);
        if (k == ImGuiKey_None) return -1;
        if (k == ImGuiKey_LeftCtrl || k == ImGuiKey_RightCtrl ||
            k == ImGuiKey_LeftShift || k == ImGuiKey_RightShift ||
            k == ImGuiKey_LeftAlt || k == ImGuiKey_RightAlt)
            mods.push_back(k);
        else
            keys.push_back(k);
        if (q == std::string::npos) break;
        p = q + 1;
    }
    if (keys.empty()) return -1;
    for (ImGuiKey m : mods) s.evs.push_back({frames++, 2, (int)m, true});
    for (ImGuiKey k : keys) s.evs.push_back({frames++, 2, (int)k, true});
    for (auto it = keys.rbegin(); it != keys.rend(); ++it)
        s.evs.push_back({frames++, 2, (int)*it, false});
    for (auto it = mods.rbegin(); it != mods.rend(); ++it)
        s.evs.push_back({frames++, 2, (int)*it, false});
    return frames;
}

// 单个动作对象解析; cursorFrame=当前脚本已占帧数(顺序数组排帧)
// 返回 0=成功(帧数已并入脚本), 负数=错误
int appendAction(Script &s, int cursorFrame, const nlohmann::json &act) {
    if (act.contains("click") && act["click"].is_object()) {
        auto &c = act["click"];
        Script tmp;
        int n = appendClick(tmp, c.value("x", 0.f), c.value("y", 0.f),
                            c.value("button", 0));
        for (auto &e : tmp.evs) { e.frame += cursorFrame; s.evs.push_back(e); }
        return n;
    }
    if (act.contains("dblclick") && act["dblclick"].is_object()) {
        auto &c = act["dblclick"];
        int f = cursorFrame;
        for (int rep = 0; rep < 2; rep++) {
            Script tmp;
            int n = appendClick(tmp, c.value("x", 0.f), c.value("y", 0.f),
                                c.value("button", 0));
            for (auto &e : tmp.evs) { e.frame += f; s.evs.push_back(e); }
            f += n + 3;  // 帧间隔拉开(双击窗口)
        }
        return f - cursorFrame;
    }
    if (act.contains("move") && act["move"].is_object()) {
        auto &m = act["move"];
        s.evs.push_back({cursorFrame, 0, 0, false, m.value("x", 0.f),
                         m.value("y", 0.f), 0, 0, ""});
        return 1;
    }
    if (act.contains("drag") && act["drag"].is_object()) {
        auto &d = act["drag"];
        if (!d.contains("from") || !d.contains("to") ||
            !d["from"].is_array() || !d["to"].is_array() ||
            d["from"].size() < 2 || d["to"].size() < 2)
            return -2;
        int frames = std::clamp(d.value("frames", 15), 2, 600);
        float x0 = d["from"][0], y0 = d["from"][1];
        float x1 = d["to"][0], y1 = d["to"][1];
        s.evs.push_back({cursorFrame, 0, 0, false, x0, y0, 0, 0, ""});
        s.evs.push_back({cursorFrame, 1, 0, true});
        for (int i = 1; i <= frames; i++) {
            float t = (float)i / frames;
            s.evs.push_back({cursorFrame + i, 0, 0, false,
                             x0 + (x1 - x0) * t, y0 + (y1 - y0) * t, 0, 0, ""});
        }
        s.evs.push_back({cursorFrame + frames, 1, 0, false});
        return frames + 1;
    }
    if (act.contains("wheel") && act["wheel"].is_object()) {
        auto &w = act["wheel"];
        s.evs.push_back({cursorFrame, 0, 0, false, w.value("x", 0.f),
                         w.value("y", 0.f), 0, 0, ""});
        s.evs.push_back({cursorFrame, 4, 0, false, 0, 0,
                         w.value("dx", 0.f), w.value("dy", 0.f), ""});
        return 1;
    }
    if (act.contains("key") && act["key"].is_string()) {
        Script tmp;
        int n = appendKey(tmp, act["key"].get<std::string>());
        if (n < 0) return -3;
        for (auto &e : tmp.evs) { e.frame += cursorFrame; s.evs.push_back(e); }
        return n;
    }
    if (act.contains("text") && act["text"].is_string()) {
        s.evs.push_back({cursorFrame, 3, 0, false, 0, 0, 0, 0,
                         act["text"].get<std::string>()});
        return 1;
    }
    if (act.contains("wait") && act["wait"].is_number()) {
        return std::clamp(act["wait"].get<int>(), 0, 600);
    }
    return -4;  // 未知动作
}

}  // namespace

// ── 主线程: NewFrame 前每帧 ──
void pumpEvents() {
    ImGuiIO &io = ImGui::GetIO();
    std::lock_guard lk(g_mtx);
    ++g_frame;
    for (auto it = g_scripts.begin(); it != g_scripts.end();) {
        for (const Ev &e : it->evs) {
            if (it->base + e.frame != g_frame) continue;
            switch (e.kind) {
            case 0: io.AddMousePosEvent(e.x, e.y); break;
            case 1: io.AddMouseButtonEvent(e.a, e.down); break;
            case 2: io.AddKeyEvent((ImGuiKey)e.a, e.down); break;
            case 3: io.AddInputCharactersUTF8(e.text.c_str()); break;
            case 4: io.AddMouseWheelEvent(e.wx, e.wy); break;
            }
        }
        if (g_frame >= it->base + it->lastFrame())
            it = g_scripts.erase(it);
        else
            ++it;
    }
}

// ── 主线程: Render 前每帧 ──
// (#2703) 惰性快照: 仅 query 挂起(或首帧)才重建 — 每帧全窗口树 json 重建
// (字符串构造+堆分配, xin 4K 实测 ~1.8ms/帧)在无人查询时是纯浪费。
static std::atomic<bool> g_snapWanted{false};
static bool g_snapEverBuilt = false;
void snapshotWindows() {
    if (!g_snapWanted.load(std::memory_order_relaxed) && g_snapEverBuilt)
        return;
    g_snapWanted.store(false, std::memory_order_relaxed);
    g_snapEverBuilt = true;
    ImGuiContext &g = *GImGui;
    ImGuiIO &io = ImGui::GetIO();
    nlohmann::json arr = nlohmann::json::array();
    for (ImGuiWindow *w : g.Windows) {
        if (!w->Active) continue;   // 只报本帧活跃(死窗口/占位不列)
        nlohmann::json j;
        const char *hash = std::strstr(w->Name, "###");
        j["name"] = hash ? std::string(w->Name, (size_t)(hash - w->Name))
                         : std::string(w->Name);
        j["full_name"] = w->Name;
        j["id"] = (unsigned)w->ID;
        j["x"] = w->Pos.x; j["y"] = w->Pos.y;
        j["w"] = w->Size.x; j["h"] = w->Size.y;
        j["collapsed"] = w->Collapsed;
        unsigned fl = (unsigned)w->Flags;
        j["flags"] = fl;
        j["popup"] = (fl & ImGuiWindowFlags_Popup) != 0;
        j["modal"] = (fl & ImGuiWindowFlags_Modal) != 0;
        j["child"] = (fl & ImGuiWindowFlags_ChildWindow) != 0;
        j["tooltip"] = (fl & ImGuiWindowFlags_Tooltip) != 0;
        // (#3070 F7) 面板宽度自引用反馈环排查项: 仍用 AlwaysAutoResize 的窗口(全项目16处)
        // 配合连续采样 w 是否单调增长即可定位(F8 全项目排查复用本字段, 无需新基础设施)
        j["auto_resize"] = (fl & ImGuiWindowFlags_AlwaysAutoResize) != 0;
        j["hovered"] = (g.HoveredWindow == w);
        j["focused"] = (g.NavWindow == w);
        arr.push_back(std::move(j));
    }
    g_windowsSnap = std::move(arr);
    g_ioSnap = {
        {"mouse_x", io.MousePos.x}, {"mouse_y", io.MousePos.y},
        {"mouse_down", {io.MouseDown[0], io.MouseDown[1], io.MouseDown[2]}},
        {"want_text", io.WantTextInput},
        {"hovered_window", g.HoveredWindow ? g.HoveredWindow->Name : ""},
        {"focused_window", g.NavWindow ? g.NavWindow->Name : ""},
        {"display_w", io.DisplaySize.x}, {"display_h", io.DisplaySize.y},
    };
}

bool injectingMouse() {
    std::lock_guard lk(g_mtx);
    for (const auto &s : g_scripts)
        for (const auto &e : s.evs)
            if (e.kind == 1) return true;
    return false;
}

// ── RPC (任意线程) ──
bool rpc(const char *op, const nlohmann::json &args, nlohmann::json &out) {
    if (!strcmp(op, "query")) {
        // (#2703) 惰性快照: 标记挂起→主线程 lambda 内按需构建(本帧已构建
        // 则 wanted=false 零成本), 保证 query 恒读到新鲜窗口树
        g_snapWanted.store(true, std::memory_order_relaxed);
        out = fcc::mainThreadSync<nlohmann::json>([] {
            snapshotWindows();
            nlohmann::json j;
            j["windows"] = g_windowsSnap;
            j["io"] = g_ioSnap;
            j["frame"] = g_frame;
            return j;
        }, nlohmann::json(), 800);
        if (out.is_null()) { out["error"] = "ui.query: main thread busy"; return true; }
        return true;
    }
    if (!strcmp(op, "input")) {
        Script s;
        int cursor = 0;
        // 动作序列: {actions:[...]}(RPC协议args恒为object — parseArgs
        // 非object body吞为空对象) 或裸数组(lua直调形态)
        const nlohmann::json *acts = nullptr;
        if (args.contains("actions") && args["actions"].is_array())
            acts = &args["actions"];
        else if (args.is_array())
            acts = &args;
        if (acts) {                                 // 顺序脚本
            for (const auto &act : *acts) {
                int n = appendAction(s, cursor, act);
                if (n < 0) {
                    out["error"] = "ui.input: bad action at offset " +
                                   std::to_string(cursor);
                    return true;
                }
                cursor += n;
            }
        } else {                                     // 单动作
            int n = appendAction(s, 0, args);
            if (n < 0) { out["error"] = "ui.input: bad action (need click/move/drag/wheel/key/text/wait)"; return true; }
            cursor = n;
        }
        if (s.evs.empty()) { out["error"] = "ui.input: empty script"; return true; }
        {
            std::lock_guard lk(g_mtx);
            s.base = g_frame + 1;                    // 下一帧起发射
            g_scripts.push_back(std::move(s));
        }
        out["ok"] = true;
        out["frames"] = cursor;
        return true;
    }
    out["error"] = std::string("uia: unknown op '") + op + "'";
    return true;
}

}  // namespace uia
