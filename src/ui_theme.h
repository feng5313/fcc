#pragma once
// ============================================================================
// UI 主题辅助函数声明
// getAccentColor:  返回基于主题文字色派生的强调色（用于分类标题等）
// saveDefaultUITheme: 保存 ImGui 默认样式到快照（在 CreateContext 后调用）
// restoreDefaultUITheme: 恢复 ImGui 默认样式
// uiPanelScale: 面板自适应缩放系数（当前UI字号/基准15px; 字体放大时面板等比放大防裁切）
// uiPx: 逻辑像素 → 面板缩放像素（uiPanelScale × logicalPx）
// 实现在 renderer.cpp 中
// ============================================================================
struct ImVec4;  // 前向声明，避免引入 imgui.h

ImVec4 getAccentColor();

// 保存当前 ImGui 样式为"默认主题"快照（在 ImGui::CreateContext 后、任何修改前调用）
void saveDefaultUITheme();

// 恢复 ImGui 默认主题（Dark 主题快照）
void restoreDefaultUITheme();

// 面板自适应缩放: 基准字号15px → 1.0; uiFontSize=30 → 2.0
// 粒子/声浪/性能/图层/工具面板的固定像素尺寸应乘此系数, 字体放大时等比放大
float uiPanelScale();

// 逻辑像素(基准15px字号下的设计尺寸) → 实际像素
float uiPx(float logicalPx);

// ============================================================================
// 媒体面板主题色（音乐/视频控制面板）#1612
// 默认主题 → 返回面板原始硬编码颜色（外观零变化）
// 自定义主题 → 由 themeBg/themeText/themeAccent 派生（保持 alpha 语义）
// 实现在 renderer.cpp
// ============================================================================

// 面板/弹窗背景
unsigned int mpPanelBg(int a);      // 主面板背景 (10,10,15)
unsigned int mpPopupBg(int a);      // 小弹窗背景 (15,15,20)
unsigned int mpPopupBgSolid(int a); // 均衡器实底弹窗 (18,18,24)

// 边框/分隔线
unsigned int mpBorder(int a);       // 顶边高亮线 (80,80,90)
unsigned int mpSeparator(int a);    // 分隔线 (60,60,70)
unsigned int mpPopupBorder(int a);  // 弹窗边框 (60,60,75)

// 文字
unsigned int mpText(int a);         // 普通文字 (190,190,200)
unsigned int mpTextHi(int a);       // 当前项文字 (255,255,255)
unsigned int mpTextDim(int a);      // 弱文字 (160,160,170)
unsigned int mpTextDim2(int a);     // 次弱文字/未选中图标 (120,120,130)
unsigned int mpTitle(int a);        // 弹窗标题 (180,180,195)

// 图标与交互高亮
unsigned int mpIcon(int a);         // 图标 (210,210,215)
unsigned int mpIconHi(int a);       // 高亮图标 (180,180,190)
unsigned int mpIconAux(int a);      // 图标内辅助线 (168,168,168) #1615 编辑器图标辅助线
unsigned int mpIconAuxDim(int a);   // 图标内暗辅助线 (100,100,110) #1615 编辑器合并图标顶线
unsigned int mpHov(int a);          // 悬停底 (白 40/255 透明度)
unsigned int mpAct(int a);          // 按下底 (白 70/255 透明度)

// 选中项（列表当前曲目等）
unsigned int mpSelBg(int a);        // 选中底 (40,60,100)
unsigned int mpSelFg(int a);        // 选中前景 (80,220,80)

// 进度条/音量三角
unsigned int mpTrack(int a);        // 槽 (60,60,70)
unsigned int mpTrackFill(int a);    // 填充 (180,180,190)
unsigned int mpKnob(int a);         // 手柄 (230,230,235)

// 均衡器滑块/按钮（ImGui 样式）
unsigned int mpFrameBg(int a);      // (35,35,45)
unsigned int mpFrameBgHovered(int a); // (50,50,65)
unsigned int mpFrameBgActive(int a);  // (60,60,80)
unsigned int mpBtn(int a);          // (50,50,65)
unsigned int mpBtnHovered(int a);   // (70,70,90)
unsigned int mpBtnActive(int a);    // (90,90,110)
unsigned int mpGrab(int a);         // 滑块手柄 (100,160,220)
unsigned int mpGrabActive(int a);   // (130,180,240)
unsigned int mpTextBtn(int a);      // 按钮文字 (200,200,210)

// 功能语义色（非主题派生，仅换算 helper：蓝/绿/红/橙信息色随文字亮度自适应）
unsigned int mpInfoBlue(int a);     // 下载歌词/加载 (100,200,255)
unsigned int mpInfoGreen(int a);    // 保存 (100,220,150)
unsigned int mpInfoRed(int a);      // 右声道标签 (255,170,160)
unsigned int mpEqPos(int a);        // EQ 正增益 (100,200,120)
unsigned int mpEqPosHi(int a);      // EQ 正增益激活 (130,230,150)
unsigned int mpEqNeg(int a);        // EQ 负增益 (220,160,80)
unsigned int mpEqNegHi(int a);      // EQ 负增益激活 (240,180,100)
