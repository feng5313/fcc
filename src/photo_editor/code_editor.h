#pragma once
// ============================================================================
// code_editor.h — (#15387) 元数据文本条目语法高亮编辑器 (lua/json 分色自绘)
//
// Overlay 技术: InputTextMultiline(文字透明) 提供全部编辑能力(输入/选区/撤销/
// IME/滚动), 本模块按行自绘分色文本 + 行号, 位置逐像素复刻 imgui 内部绘制
// 公式(draw_pos = child.DecoOuter + FramePadding - Scroll), 与光标/选区对齐。
//
// 语法检查: Lua=lua插件导出 fcc_lua_check_syntax(独立 scratch lua_State 仅
// 编译不执行); JSON=nlohmann parse。插件缺席时跳过检查(返回不可用)。
// ============================================================================
#include <stddef.h>
#include <imgui.h>
#include <string>

namespace codeedit {

enum class Lang : uint8_t { Plain, Lua, Json };

// 条目名后缀判定语言(".lua"/".json", 大小写不敏感); 其他=Plain(不高亮)
Lang LangFromName(const char* name);

// 高亮多行编辑器。返回 true=文本被修改(语义同 InputTextMultiline)。
// size.x<0 → 用可用宽度(含行号列)。readOnly=只读(仍可滚动/选择复制)。
bool Editor(const char* label, char* buf, size_t bufSize, const ImVec2& size,
            Lang lang, bool readOnly);

// 语法检查。有错返回 true 并填 err("行N: 消息", 可能无行号)。
// lang=Plain → false。插件缺席(lua) → false(无法判定, 不报错误)。
bool CheckSyntax(const char* text, Lang lang, std::string& err);

} // namespace codeedit
