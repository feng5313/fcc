# fcc imgui Windows 系统 emoji 字体支持 — 详细开发方案

> 目标：让本项目 UI 文本（文件名/歌词/标题/插件文本等）自动以 Windows 自带
> Segoe UI Emoji（COLR 矢量彩色）渲染 emoji，与中文主字体无缝混排。
> 结论：全链路可行性已逐环节源码验证，核心改动集中在
> `CMakeLists.txt`（1 行宏）与 `src/font_registry.cpp`（~120 行），预计 1~2 个文件。

---

## 1. 现状与根因

现象：UI 中 emoji（😀 U+1F600 等）显示为 `?`（ImFont::FallbackChar）。

根因有三层，缺一不可：

| # | 环节 | 现状 | 后果 |
|---|------|------|------|
| 1 | 字符宽度 | 未定义 `IMGUI_USE_WCHAR32`，`ImWchar == ImWchar16`（imgui.h:274-277） | astral 平面 emoji（U+1F000+）UTF-8 解码后被截为 `U+FFFD`，**字符层就丢失** |
| 2 | 字体源 | 主字体 NSimSun/msyh 无 emoji 字形；未挂 Segoe UI Emoji 源 | 无字形可查，回退 `?` |
| 3 | 彩色渲染 | 未启用 `ImGuiFreeTypeLoaderFlags_LoadColor` | 即使有字形也只是黑白轮廓 |

另注意：`GetGlyphRangesChineseSimplifiedCommon` 只覆盖 BMP，但 imgui 1.92 动态
字体系统下 glyph ranges 仅用于 legacy 预烘焙（imgui_draw.cpp:3535
`ImFontAtlasBuildLegacyPreloadAllGlyphRanges`），动态加载按 codepoint 查 cmap，
与 ranges 无关——**astral 支持的真正闸门只有 ImWchar 位宽**。

## 2. 技术原理（全部源码级验证，行号可复核）

### 2.1 渲染链路：COLR 自动合成 → BGRA → RGBA32 图集 → 不 tint

1. **FreeType 2.13.2（vendored）COLR 自动合成**
   `src/base/ftobjs.c:4746-4829`：`FT_Render_Glyph_Internal` 中，加载时带
   `FT_LOAD_COLOR` 且字体含 COLR 层（`FT_Get_Color_Glyph_Layer`）则：
   新建临时 glyph slot → 逐层 `FT_Load_Glyph(FT_LOAD_RENDER)`（剥离
   FT_LOAD_COLOR 防递归）→ `sfnt->colr_blend`（src/sfnt/ttcolr.c:1740
   `tt_face_colr_blend_layer`，取 CPAL 调色板颜色）按 alpha-over 合成到
   `FT_PIXEL_MODE_BGRA` 位图；任一层失败则回退轮廓渲染。
   **应用层无需调用 FT_Palette_Select**（CPAL 默认调色板自动生效），
   **无需自己实现逐层合成**。

2. **imgui_freetype（vendored 1.92.9 WIP）已内建彩色支持**
   - `misc/freetype/imgui_freetype.h:39`：`ImGuiFreeTypeLoaderFlags_LoadColor = 1 << 8`
     （注释：Enable FreeType color-layered glyphs）
   - `imgui_freetype.cpp:208-209`：该 flag → `LoadFlags |= FT_LOAD_COLOR`
   - `imgui_freetype.cpp:296-308`：`BlitGlyph` 已处理 `FT_PIXEL_MODE_BGRA`
     （预乘 alpha → 直通 alpha，IM_COL32 展开）
   - `imgui_freetype.cpp:565`：`out_glyph->Colored = (pixel_mode == FT_PIXEL_MODE_BGRA)`
   - `imgui_freetype.cpp:567`：字形以 `ImTextureFormat_RGBA32` 写入图集

3. **imgui 核心（1.92.9 WIP 动态字体系统）**
   - 图集纹理默认 `TexDesiredFormat = ImTextureFormat_RGBA32`（imgui_draw.cpp:2665），
     彩色字形无格式冲突
   - 渲染时彩色字形不 tint：`imgui_draw.cpp:5975`
     `ImU32 glyph_col = glyph->Colored ? col_untinted : col;`
   - 动态图集（`ImGuiBackendFlags_RendererHasTextures`）：字形按需加载、
     纹理按需扩页上传，无预烘焙，emoji 未用到即零成本

4. **DX11 后端（vendored 官方 backend）**
   `backends/imgui_impl_dx11.cpp:632` 设置 `RendererHasTextures`，
   `:365 ImGui_ImplDX11_UpdateTexture` 处理 `ImTextureData` 动态创建/更新。
   项目 `main_dx11.cpp:2733-2734` 直接使用官方
   `ImGui_ImplWin32_Init + ImGui_ImplDX11_Init`，后端层**零改动**。

### 2.2 字体源回退：MergeMode 多源 + 跨源按需查找

- `ImFontConfig::MergeMode`（imgui.h:3591）：合并到同一 ImFont；
  目标字体 = `cfg.DstFont`，否则 `Fonts.back()`（imgui_draw.cpp:3091）
- 缺字形时 `ImFontBaked_BuildLoadGlyph`（imgui_draw.cpp:4557+）遍历
  `font->Sources[]`，用 `FontSrcContainsGlyph`（= FT cmap 查询，
  imgui_freetype.cpp:573-579）找到含该 codepoint 的源后加载
  ——**同一 ImFont 内跨源回退是 1.92 原生行为**：文字优先主字体，
  emoji 落到 Segoe UI Emoji 源，顺序即 Sources 添加顺序
- `SizePixels = 0` 的 merge 源自动继承主字体尺寸（imgui_draw.cpp:4720），
  字号 DPI 缩放时同步，无需手动管理

### 2.3 输入链

WM_CHAR → `AddInputCharacterUTF16` 支持代理对（imgui_impl_win32.cpp:787-815，
2020-03-03 起），UTF-16 输入的 emoji 可完整进入 imgui 文本栈。

## 3. 已知限制（FreeType 无 shaping，须如实设计边界）

imgui/FreeType 不做 GSUB shaping（连字/变体选择），以下按 codepoint 直查 cmap：

| 序列类型 | 例 | 行为 | 对策 |
|----------|-----|------|------|
| 单 codepoint emoji | 😀🚀❤️⚽ | 完美彩色渲染 | v1 目标，全部覆盖 |
| 变体选择符 VS16 | 🙂+U+FE0F | U+FE0F 无 cmap 映射 → 末尾多出 `?` | 文本规范化过滤（见 §4.3） |
| ZWJ 组合序列 | 👨‍👩‍👧 (U+200D) | 各组件独立显示（拆开、有 `?`） | 过滤 U+200D，退化为首个组件 |
| 肤色修饰符 | 👍+U+1F3FB | 修饰符有 cmap → 显示独立肤色块 | 过滤 U+1F3FB..U+1F3FF |
| 国旗 regional pair | 🇨🇳 | RI 无 ligature 触发 → 两个字母字符 | 过滤 U+1F1E6..U+1F1FF |

上述过滤只影响 4 个 BMP/SMP 区段，`RemoveEmojiModifiers()` 一次遍历完成；
不做 HarfBuzz 集成（依赖+复杂度不成比例，v2 再议）。

## 4. 改动清单

### 4.1 构建系统 — `CMakeLists.txt`（1 行）

```cmake
# imgui target 定义处（~L725 target_compile_definitions(imgui PUBLIC IMGUI_ENABLE_FREETYPE) 同排）
target_compile_definitions(imgui PUBLIC IMGUI_ENABLE_FREETYPE IMGUI_USE_WCHAR32)
```

- 不改 vendored `imconfig.h`（submodule 升级会丢 patch），宏走 CMake 传递
- 影响：ImWchar 16→32 位，imgui ABI 全变 → 全量重编译（`build.bat` 自然处理）
- 项目侧适配：`ImWchar` 使用点（`font_registry.cpp` uiGlyphRanges 的
  `ImVector<ImWchar>`）自动适配，无需改代码
- 内存：`ImFontBaked::IndexLookup/IndexAdvanceX` 为稠密数组，按最高使用
  codepoint 扩容（imgui_draw.cpp:4541 `ImFontBaked_BuildGrowIndex`）。
  含 emoji 的字体单 baked 约 128K 项 × 8B ≈ 1MB（项目字号少，量级可接受；
  仅实际显示过 emoji 的字体触发）
- 兼容：imgui 为静态库，插件 ABI 表（fcc_plugin_api）不含 ImWchar 接口，无跨界泄漏

### 4.2 字体注册表 — `src/font_registry.cpp`（核心，~120 行）

1) **emoji 源发现**（新增静态函数）：

```cpp
// 返回 Segoe UI Emoji 文件路径；Win10/11 恒带，精简系统缺失时返回空（保持现状）
static std::string findEmojiFontFile() {
    const wchar_t* candidates[] = {
        L"C:\\Windows\\Fonts\\seguiemj.ttf",      // Win10/11 标准
        L"C:\\Windows\\Fonts\\Seguiemj.ttf",      // 大小写兜底
    };
    for (auto* p : candidates)
        if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES)
            return utf8(p);
    return "";
}
```

2) **merge emoji 源**（新增函数，供两处接入点调用）：

```cpp
// 给已加载字体挂 Segoe UI Emoji 彩色回退源；失败不影响主字体
static void mergeEmojiSource(ImFont* dstFont) {
    static std::string emojiPath = findEmojiFontFile();   // 进程内只探测一次
    if (emojiPath.empty() || !dstFont) return;
    ImFontConfig cfg;
    cfg.MergeMode = true;
    cfg.DstFont = dstFont;                                 // 显式指定，不依赖 Fonts.back()
    cfg.FontNo = 0;                                        // seguiemj.ttf 单 face
    cfg.FontLoaderFlags = ImGuiFreeTypeLoaderFlags_LoadColor;  // COLR→BGRA
    cfg.SizePixels = 0.0f;                                 // 继承主字体尺寸(1.92 动态继承)
    ImGui::GetIO().Fonts->AddFontFromFileTTF(emojiPath.c_str(), 0.0f, &cfg, nullptr);
}
```

要点：
- `GlyphRanges = nullptr`：动态系统按 cmap 查询加载，无需声明 ranges
  （ranges 仅 legacy 预烘焙消费，见 §1）；显式 emoji ranges 亦可但无必要
- 不加 hinting flag：COLR 逐层合成走 outline 渲染，`FT_LOAD_TARGET_NORMAL` 默认即可
- `FontData` 常驻：1.92 起 AddFontFromFileTTF 数据须存活整个 atlas 生命周期
  （imgui.h:3588），seguiemj.ttf ~10MB 常驻内存，可接受
- 失败路径：文件缺失/加载失败时仅少 emoji 回退，主字体不受影响（与现状一致）

3) **接入点（两处）**：

- `loadDefaultFont()`：主字体 AddFontFromFileTTF 成功后（含 AddFontDefault()
  兜底分支）调 `mergeEmojiSource(font)`
- `ensureFontLoaded()`：懒加载 AddFontFromFileTTF 成功后调 `mergeEmojiSource(font)`

覆盖面：默认 UI 字体、歌词字体、用户懒加载的任意系统字体统一获得 emoji 回退；
`getUIFont/getLyricsFont` 的 `'中'` 探测逻辑不受影响（merge 源无 CJK 字形，
`IsGlyphInFont` 遍历 Sources 但 emoji 源不含 U+4E2D，探测语义不变）。

### 4.3 文本规范化 — 新增 `src/text_emoji_filter` 或并入 font_registry（~40 行）

```cpp
// 移除 imgui/shaping 无法表达的 emoji 修饰序列（§3 表格）：
// U+FE0F/VS15、U+200D/ZWJ、U+1F3FB..1F3FF 肤色、U+1F1E6..1F1FF 国旗RI
std::string sanitizeEmojiForImgui(const char* utf8);
```

- 调用点：歌词文本、mpv 媒体标题、窗口标题/toast 等 emoji 高发入口
- v1 最小集：歌词 + 媒体标题两处接入；其余入口按需追加

### 4.4 视觉调优（可选迭代）

- seguiemj UPM 内 emoji 满幅 1em，与主字体同 px 时视觉偏大；
  需要时给 emoji 源 `cfg.SizePixels = 主字号 × 0.85~0.95`（此时放弃继承，
  需在字号变更处同步）+ `GlyphOffset.y` 基线微调；实测定参，v1 先用继承
- 彩色位图无 hinting/无 ClearType，尺寸非整像素不影响观感

## 5. 测试计划

1. **编译**：`build.bat` 全量重编译通过，零新警告（PCH 覆盖 imgui.h 变更）
2. **功能验证**（`--debug-server`，测试实例必须 `--exit-sec 5`）：
   - 临时在设置面板某标题字符串加 `"😀🚀😀 中文混排 ❤️⚽"`（验证后还原），
     `curl /screenshot?fmt=png` 截图确认彩色 emoji 呈现
     （视觉判读限识别物体名称/显著特征：彩色圆脸/火箭轮廓可辨）
   - `--debug` 日志确认 `[字体]` merge 成功、无 FreeType 报错
   - 歌词/标题含 emoji 的真实媒体文件走查（含 VS16 序列确认过滤生效）
3. **回归**：默认中文字体渲染、字体选择列表、歌词字号/DPI 缩放不受影响；
   精简无 seguiemj 环境（改名文件模拟）启动不崩溃、无 emoji（现状）
4. **性能**：首帧含 100+ emoji 文本的帧耗时（COLR 合成一次性成本）；
   `--debug` 观察图集纹理页增长与上传频率

## 6. 风险与缓解

| 风险 | 缓解 |
|------|------|
| `IMGUI_USE_WCHAR32` 全局 ABI 变更 | 独立提交先行编译验证；无外部 imgui 二进制依赖 |
| 稠密索引内存膨胀（~1MB/baked） | 仅显示过 emoji 的字体触发；字号有限；监控后如需优化再改分页 |
| seguiemj 未来版本移除 COLRv0 | 微软向后兼容承诺；失败路径=回退现状 `?`，不崩溃 |
| 无 seguiemj（Win7/精简系统） | `findEmojiFontFile()` 返回空即跳过，行为=现状 |
| 旧 FreeType 合成 bug（2.11.0 crash） | vendored 2.13.2 已修复（imgui_freetype.cpp:229 注释指向的 issue） |

## 7. 实施步骤（建议提交切分）

1. **提交A**：CMakeLists 加 `IMGUI_USE_WCHAR32` → `build.bat` 全量编译回归
2. **提交B**：font_registry emoji 源发现 + mergeEmojiSource + 两处接入
3. **验证**：§5.2 临时文本截图验证（彩色 emoji 呈现），验证后还原临时文本
4. **提交C**：文本规范化过滤 + 歌词/标题入口接入
5. **提交D**（可选）：视觉调优参数、内存/性能观测结论回填本文档

## 8. 工作量

| 项 | 规模 |
|----|------|
| CMakeLists.txt | +0 行（改 1 行宏） |
| font_registry.cpp | ~120 行（发现+merge+接入） |
| 文本过滤（新函数+接入） | ~60 行 |
| 合计 | ~180 行，2~3 文件，无 vendored 补丁，无后端改动 |

