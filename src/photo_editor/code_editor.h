#pragma once
// ============================================================================
// code_editor.h — (#15387) 元数据文本语法高亮编辑器 + (#15445) 专业文本编辑面板
//
// Overlay 技术: InputTextMultiline(文字透明) 提供全部编辑能力(输入/选区/撤销/
// IME/滚动), 本模块按行自绘分色文本 + 行号, 位置逐像素复刻 imgui 内部绘制
// 公式(draw_pos = child.DecoOuter + FramePadding - Scroll), 与光标/选区对齐。
// ⇒ 不换行(折行的可视行与逻辑行不一一对应, 行号/分色自绘会错位)。
//
// 语法检查: Lua=lua插件导出 fcc_lua_check_syntax(独立 scratch lua_State 仅
// 编译不执行); JSON=nlohmann parse; XML=标签配对自校验。插件缺席时跳过检查。
// ============================================================================
#include <stddef.h>
#include <functional>
#include <string>
#include <vector>
#include <imgui.h>

namespace codeedit {

// 高亮语言。Auto=按条目名/内容判定(面板"自动"档)。
enum class Lang : uint8_t { Auto = 0, Plain, Lua, Json, Yaml, Xml };

// 条目名后缀判定语言(.lua/.json/.yaml/.yml/.xml/.html/.htm); 未知=Plain。
Lang LangFromName(const char* name);
// want=Auto 时解析: 名称优先, 名称未知按内容嗅探(首非空白 '{'/'[' → Json)。
Lang LangResolve(Lang want, const char* name, const char* text);
// 语言显示名(专有名词不译; "自动"/"纯文本"为 i18n 键)。
const char* LangLabel(Lang lang);

// 高亮多行编辑器。返回 true=文本被修改(语义同 InputTextMultiline)。
// size.x<0 → 用可用宽度(含行号列)。readOnly=只读(仍可滚动/选择复制)。
// grow=可扩容缓冲: 启用 ImGuiInputTextFlags_CallbackResize。InputText 激活期要求
// buf_size > 文本长度, 按内容精确分配(size=内容+1)的缓冲会静默吞掉键入字符(#15477)。
bool Editor(const char* label, char* buf, size_t bufSize, const ImVec2& size,
            Lang lang, bool readOnly, std::vector<char>* grow = nullptr);

// 语法检查。有错返回 true 并填 err("行N: 消息", 可能无行号)。
// lang=Plain/Auto → false。插件缺席(lua) → false(无法判定, 不报错误)。
bool CheckSyntax(const char* text, Lang lang, std::string& err);

// ── (#15445) 标准编辑命令 — 作用于 label 对应 InputText 状态(须与控件同
//    PushID 作用域取 ID)。状态缺席=空操作返回 false(调用方据此禁用按钮)。 ──
enum class Cmd : uint8_t { Undo, Redo, Cut, Copy, Paste, SelectAll };
bool RunCmd(const char* label, Cmd cmd);
bool stateAlive(const char* label);

// 光标/选区信息(行/列 1-based; selBytes=选区字节数)。状态缺席 → valid=false。
struct Caret { bool valid = false; int line = 0; int col = 0; int selBytes = 0; };
Caret caretInfo(const char* label);

// 设置选区(字节偏移)并让滚动跟随光标 — 查找定位用。
// (#15478风主令) 本 imgui fork 只保留一个全局 InputTextState(imgui_internal.h:3800
// GetInputTextState 仅在本控件持有激活时非空), 查找框取焦后编辑器态即被夺走, 且 imgui
// 非激活期不画选区(imgui_widgets.cpp:4718 RENDER_SELECTION_WHEN_INACTIVE=false)。
// ⇒ 选区改由本模块自维护(态在手时同步 imgui), 未激活时由 Editor() 自绘高亮/滚动到可见。
void selectRange(const char* label, int start, int end);
// 读自维护选区(字节)。无选区/切换条目后 → false。
bool selectionRange(const char* label, int* start, int* end);
// 清空自维护选区(面板重开/切换条目)。
void clearSelection();

// ── 查找/替换(UTF-8 字节偏移语义) ──
struct FindOpt { bool matchCase = false; bool wholeWord = false; bool regex = false; };
// 从 from 向后查找。命中返回起始字节并置 *matchLen, 未命中返回 -1。
// opt.regex 且表达式非法 → 置 *errOut(非空指针时)并返回 -1。
int findMatch(const std::string& text, const std::string& needle, int from,
              const FindOpt& opt, int* matchLen, std::string* errOut = nullptr);
// 统计命中数(regex 非法 → 0, 置 *errOut)。
int countMatches(const std::string& text, const std::string& needle, const FindOpt& opt,
                 std::string* errOut = nullptr);
// 全部替换 → 返回替换次数(needle 空 / regex 非法 → 0)。
int replaceAll(std::string& text, const std::string& needle, const std::string& repl,
               const FindOpt& opt);

// 行号(1-based)→字节偏移(空文本/越界钳到末尾)。跳转行与自测用。
int byteOffsetOfLine(const char* text, int line);

// ── (#15445) 专业文本编辑面板(独立浮动窗口, 工具条+查找替换+高亮编辑+状态栏) ──
struct PanelState {
    std::string boundName;                 // 绑定条目名(变化=重新开窗并复位状态)
    std::string orig;                      // 开窗时内容快照("已修改"判定/"放弃修改")
    bool findOpen = false;                 // 查找区展开
    bool replaceOpen = false;              // 替换行显示
    char find[256] = {0};                  // 查找串
    char repl[256] = {0};                  // 替换串
    FindOpt opt;                           // 区分大小写/全词/正则
    int langSel = (int)Lang::Auto;         // Lang 枚举值(0=自动)
    float zoom = 1.0f;                     // 字号倍率(0.6~2.5)
    int matches = -1;                      // 命中计数(-1=未查/非法)
    std::string findErr;                   // 正则非法提示
    bool focused = false;                  // 本帧是否持有键盘焦点
    bool fresh = true;                     // 首帧(抢焦点)
    bool edited = false;                   // 本帧文本被修改(面板内命令/键入)
    bool modified = false;                 // 缓冲与打开时基准不同(未保存)
    // (#15459) 跳转行(Ctrl+G, 模态输入): gotoOpen=弹窗请求/显示, gotoLine=目标行(1-based)
    bool gotoOpen = false;
    int  gotoLine = 1;
    // (#15459) 查找条刚打开 → 下一帧把键盘焦点交给查找输入框(专业编辑器行为)
    bool findFocusReq = false;
    // (#15478风主令) 语法检查改手动(状态栏超链接按钮触发): 结果显示在状态栏,
    // 内容相对 checkedText 变化即失效。
    bool syntaxChecked = false;
    bool syntaxBad = false;
    std::string syntaxErr;
    std::string checkedText;
    // (#15478风主令) 待执行动作(编辑器渲染之后统一执行): 菜单/查找条先于编辑器控件渲染,
    // 此时 imgui 编辑态与缓冲属于上一帧 ⇒ 直接执行会「查找/替换无效」。0=无。
    int pending = 0;
    int curMatch = 0;                      // 当前命中序号(1-based, 0=未定位)
    int selStart = -1, selEnd = -1;        // 自维护选区快照(状态栏/rpc 验收)
    int caretLine = 0, caretCol = 0;       // 光标行/列快照(未激活时取选区起点)
};

// 面板待执行动作(与 PanelState::pending 取值对应)。
enum class Pend : uint8_t { None = 0, FindNext, FindPrev, ReplaceOne, ReplaceAll, FormatJson };

struct PanelCallbacks {
    std::function<void()> onExport;        // 「文件→导出」: 把内容写到外部文件
    std::function<void()> onImport;        // 「文件→导入」: 外部文件内容载入缓冲(空=不显示)
    std::function<void()> onSave;          // 底部「保存」: 写回宿主(条目/容器)并关闭面板(空=不显示)
};

// 渲染面板(每帧调用)。buf=编辑缓冲(末尾含 '\0'), 编辑结果原地写回。
// 返回 false=用户请求关闭(调用方清除打开下标)。
bool EditorPanel(const char* id, PanelState& st, const std::string& entryName,
                 bool readOnly, std::vector<char>& buf, const PanelCallbacks& cb,
                 const char* hint = nullptr);

// 任一文本面板本帧持有键盘焦点 — #15445: Ctrl+F 归查找, 全局"打开文件位置"让路。
bool panelFocused();

// 纯逻辑自测(查找/替换/语言判定/语法校验) → true=全部通过; report=逐条结果。
// 供 rpc meta.selftest 自动化验收(无 UI/无键鼠依赖)。
bool selfTest(std::string& report);
} // namespace codeedit
