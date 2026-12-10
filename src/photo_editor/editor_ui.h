#pragma once
#include "editor.h"
#include "../curve.h"   // (#2778) editorNotifyCurveMerged参数用BezierCurve

namespace editor {
// 新架构: 在renderFrame()内调用的面板渲染
void renderEditorPanels();
// 通知图层结构变化(ora加载等), 重置curve同步状态
void notifyLayersChanged();
// 重置编辑器交互状态(工具切换时调用, 清除拖拽/绘画/选区等临时状态)
void editorResetInteractionState();
// 清理编辑器UI层GPU资源 (exitEditor时调用)
void cleanupEditorUIResources();
// GPU调色后同步bg->pixels (在compositeLayers/save前调用)
void editorSyncGpuPixels();
// 编辑前烘焙: 图层有实时调色参数时把GPU调色结果固化到pixels并清除参数
// (需求#2734-6, 编辑所见即所得; 剪切/粘贴/删除等像素修改前必须调用)
void bakeAdjustForEdit(Layer* l);
// 画布设置"应用"(画布设置面板按钮与RPC共用): 全图层适配新画布尺寸
// scaleOriginal=true → GPU Lanczos3重采样(editorGpuResizeRGBA/Mask);
// false → 按九宫格锚点平移/裁剪。两阶段(先全部重采样成功再统一提交, 原子)
// 返回: 1=成功 0=GPU shader未就绪(已kick后台编译,调用方稍后重试)
//       -1=硬失败(GPU资源/纹理尺寸超限)
int editorApplyCanvasResize(int nw, int nh, bool scaleOriginal,
                            int anchorCol, int anchorRow);
// 三类效果的"应用"按钮各自独立 (#2746): 选中未锁定像素图层的对应效果GPU烘焙到
// 该图层自身像素+相应参数恢复默认+置dirty; 另两类参数保持不动, 无该类变更时no-op
void editorBakeFilters();   // 滤镜应用
void editorBakeTone();      // 调光调色应用
void editorBakeBeauty();    // 美颜应用
// 滤镜分类渲染 (编辑器工具面板与图片参数面板共用, 复用同一份控件代码):
// adj=目标数据(直接修改); onAdjust=任意滤镜值变化回调(编辑器:重置GPU调色比对
// 缓存; 图片参数面板:写实时槽+防抖落盘); showApply=显示底部"应用"烘焙按钮
// (仅编辑器); headerFlags=CollapsingHeader附加flags(如DefaultOpen)
void renderFilterSection(EditorAdjustData& adj,
                         const std::function<void()>& onAdjust,
                         bool showApply = true,
                         int headerFlags = 0);
// 调光调色/美颜分类渲染 (同上共用模式; showApply=显示底部"应用"烘焙按钮, 仅编辑器)
void renderToneSection(EditorAdjustData& adj,
                       const std::function<void()>& onAdjust,
                       bool showApply = true,
                       int headerFlags = 0);
void renderBeautySection(EditorAdjustData& adj,
                         const std::function<void()>& onAdjust,
                         bool showApply = true,
                         int headerFlags = 0);
// 旧接口兼容 (保留但不管理ImGui帧)
void updateEditor();
bool editorFrameBuilt();

// 面板状态 (供测试读取)
struct PanelState {
    bool valid=false; float pos_x=0,pos_y=0,w=0,h=0;
    bool isLeftSide=true;
};
PanelState getLeftPanelState();
PanelState getRightPanelState();

// (#15094) 图层面板自动化状态快照(验收用): 面板/列表尺寸、滚动位置、
// 长按拖动模式与目标槽位、用户拖高记忆标记。
struct LayerPanelDbg {
    float panelH=0, listH=0, scrollY=0, scrollMax=0;
    float listTop=0;                          // 列表child窗口顶边(屏幕像素)
    float outerScrollMax=0;                   // 面板外层窗口内容溢出量(应≈0)
    bool  outerScrollBarY=false;              // 外层是否画竖直滚动条(应恒false, 只留列表一条)
    float gripTop=0, gripHitH=0;              // 底部高度调节条 hit 区顶边/高度(屏幕像素)
    float rowTop0=0, rowH=0, rowStep=0;    // 首个图层行顶边/行高/行顶间距(屏幕像素)
    std::vector<int> disp;                // 本帧显示的图层行栈索引(文档序 顶→底)
    // (#15099) 统一行全量: 图层行(0,ref=栈索引)+页行(1,ref=页id)显示序混排
    std::vector<int>   rowKind, rowRef;
    std::vector<float> rowTop, rowBot;
    float rowLeft=0, rowBtn=0, rowRight=0;  // 行起点X / 图标按钮尺寸 / 行右边界(链接按钮)
    // (#3178) 顶部按钮行自动化快照: 首按钮左上(屏幕像素)/按钮尺寸 — 动画模式
    // 等结构开关按钮的 ui_click 注入定位(按钮序固定7个, 间距2)
    float topOpsX=0, topOpsY=0, topOpsBW=0;
    bool  pressed=false, scrollActive=false;  // 按下锁存 / 跟手滚动手势进行中
    bool  dragMode=false, armed=false, userSized=false;
    bool  pgDrag=false;                // (#15099-3) 整页拖动中
    int   slot=-1, to=-1, dragFrom=-1;
    int   page=-1;                     // (#15099-2/#15442 S6) 显式目标组键(页id/帧号, 组行或邻层折算)
    bool  grpFrame=false;              // (#15442 S6) 目标组键=帧号(提交端改写frame, 否则改写page)
    int   dragPg=-1, pgB=-2;           // (#15099-3) 被拖页 / 目标边界(插到该栈索引前, -1=底, -2=无)
    int   followCnt=0;              // 跟手滚动分支执行次数(诊断)
    float lastTarget=-1.f;          // 最近一次滚动目标值(诊断)
};
LayerPanelDbg getLayerPanelDbg();

// (#3053 S2) 动画设置面板自动化快照(验收用): 播放按钮/时间slider控件中心
// 坐标(ui_click 注入用) — animMode 且节渲染时每帧重填。
// (#3062 F1问题4) 播放/归零按钮已并入"播放"按钮(zero字段删除);
// (#3062 F1问题1) selFrames=面板"已选N个帧图层"数字(帧选中显示断言)。
struct AnimSetPanelDbg {
    bool valid=false;                    // 本帧动画设置节已渲染(animMode)
    float playX=0,playY=0;               // 播放/暂停按钮中心
    float clockX=0,clockY=0,clockW=0;    // 时间slider rect(中心+宽)
    int   selFrames=0;                   // 已选帧图层数(0=未选中帧图层)
    // (#3070 F7) 缓动预设按钮行(uisl::buttonRow 首个改造点)最末按钮中心/宽:
    // 自动化点击后核对 frameSpline 被套用 → 证明统一按钮行的索引分发/i18n 生效
    bool  presetRow=false;
    float presetX=0,presetY=0,presetW=0;
};
AnimSetPanelDbg getAnimSetPanelDbg();

// (#3070 F7) 工具面板宽度自动化快照(验收用): 面板当前宽 / 本帧显式宽度下限 pw /
// 上帧内容理想宽高 / 用户拖宽记忆 / 竖向滚动条态。RPC editor.info.toolPanel 暴露,
// 自动化断言"连续 N 帧 w 不单调增长"(宽度自引用反馈环违例 FAIL)。
struct ToolPanelDbg {
    float w=0,pw=0;                       // 面板宽 / pw 下限(单向控制值)
    float contentIdealW=0,contentIdealH=0;// 上帧内容理想宽高(高度单向来源, 宽度不采用)
    bool  userSized=false;                // 用户拖宽记忆生效(#15094-2 惯例)
    bool  scrollY=false;                  // 竖向滚动条(吃掉内容宽, pw 需预留其宽)
};
ToolPanelDbg getToolPanelDbg();

// 退出保存确认对话框标志 (settings_ui.cpp也需要访问)
extern bool s_showSaveDialog;

// 请求退出时异步保存进行中 → 进入"正在保存"等待对话框
// (s_exitSaveState=1: 显示进度+取消, 保存成功自动退出编辑器/失败留在编辑模式)
// 幂等: 已在等待态则不重复触发; requestExitEditor在editorIsSaving()时调用
void editorBeginExitWaitSave();
// 保存确认框已弹出时, Esc等效"取消": 关闭对话框留在编辑模式(保存转后台)
void editorCancelExitSaveDialog();

// 右键功能是否为编辑工具(非Curve): 用于抑制input_handler的右键菜单
// 返回true=右键在图片上执行编辑功能(不弹菜单), false=右键绘制曲线(可弹菜单)
bool editorRightClickIsEditTool();

// (#2759/#13506) 原 editorCurveBelongsToActiveLayer 已删除:
// 未选中的线框图层控制点同样可直接拖拽编辑, 不再有"属于选中层"拖拽权限判定。
// (#2759/#13520) 选中集同时含线框图层与可变形像素图层(Ctrl像素联动可用):
// 控制点hover提示尾部追加"Ctrl像素联动"指引
bool editorCurvePixelLinkSelected();
// (#14715) 悬停曲线属于矢量图线框图层: 控制点hover提示分写(矢量图版
// 尾部含"Ctrl+滚轮调节压力, 按住Shift微调"指引, 普通线框版不变)
bool editorHoverCurveIsVector();
// 选区像素操作 (供右键菜单调用, 内部使用s_clip)
bool editorCopySelection();   // 复制选区像素到剪贴板
bool editorCutSelection();    // 剪切选区像素
bool editorPasteSelection();  // 粘贴选区像素
void editorDeleteSelection(); // 删除选区像素(Del键功能)
bool editorHasClipboardData(); // 是否有剪贴板数据

// 控制点/选区操作 (供keybind系统调用, 支持键鼠设置UI自定义键位)
bool editorDeleteHoverCtrlPoint();   // 删除悬停控制点(D键, 可自定义)
bool editorDuplicateHoverCtrlPoint(); // 添加控制点(A键, 可自定义)
bool editorSeverHoverCtrlPoint();    // 截断悬停控制点所在线框(J键, 可自定义)
void editorClearSelection();         // 清除选区(Ctrl+D, 可自定义)
bool editorAdjustHoverAnchorPressure(float dirv,float step); // (#14708)Ctrl(+Shift)滚轮调悬停控制点压力(0.05/0.001), 重叠点全改

// 曲线修改通知(编辑器模式): 外部(右键菜单等)修改overlay曲线后调用,
// 由per-frame curve-layer sync回写图层锚点后push统一历史(undo/redo生效)
void editorNotifyCurveModifiedForHistory();

// (#2778) 线框合并/去重作用域掩码: 按syncOverlayFromCurveLayers同口径
// (visible线框图层×curveAnchors≥3锚点)顺序展开, mask[i]=1 ⇔ 曲线i属于
// "已选中且未锁定"的线框图层。hoverLayerIdx(可选出参)=悬浮曲线所属图层
// 索引。返回false=悬浮曲线(hoverCurveIdx)不在作用域内(调用方提示
// "仅对已选中且未锁定的线框图层生效"并放弃操作)。
bool editorCurveScopeMask(int hoverCurveIdx, std::vector<uint8_t>& mask,
                          int* hoverLayerIdx = nullptr);

// (#2778) 合并结果直接落地(事件驱动, 不依赖per-frame对账):
// before/after=合并前后overlay曲线快照, hostIdx=宿主曲线索引,
// hostLayerIdx=宿主曲线所在图层索引(editorCurveScopeMask出参)。
// 宿主层锚点更新为并集; 被吸收曲线所在单曲线层删除(调色关联转移宿主=
// 继承关联)/多曲线层删对应曲线; 完成后syncOverlayFromCurveLayers以
// 层=权威重建overlay+蒙版+选区(基线同步, 对账零操作)。
// 返回false=结构异常(宿主层/曲线定位失败), 调用方回退常规对账。
bool editorApplyCurveMergeResult(const std::vector<BezierCurve>& before,
                                 const std::vector<BezierCurve>& after,
                                 int hostIdx, int hostLayerIdx);

// (#2789/#13671) 分离线框: overlay线框拆为独立线框图层(宿主层正上方)并单独选中;
// 该线框已独占图层时仅单独选中该图层。返回: 2=已分离(新图层=宿主层idx+1)
// 1=已独立仅选中 0=拒绝(图层锁定/文字蒙版层含多线框) -1=曲线不在可见线框图层内
int editorSeparateCurve(int curveIdx);

// (#2853) 截断线框: 在控制点(anchorIdx)处截断 overlay 曲线(curveIdx=展开序)
// — 复制该点为首尾端点(互不连接): 闭合线框→非闭合曲线(锚点环以截断点
// 重排+尾部复制); 非闭合曲线→两段(第二段同层紧随其后, isRect/inverted/
// open/矢量样式继承)。层=权威直接改层(同editorApplyCurveMergeResult事件
// 驱动确定性同步 — 对账间接同步会给新增段建通用层丢矢量样式), 完成后
// syncOverlayFromCurveLayers重建, pending机制push统一历史(undo/redo生效)。
// 返回: 2=已拆两段 1=已截断为非闭合 0=拒绝(非闭合曲线端点/锚点不足)
// -1=曲线不在可见线框图层内 -2=图层锁定/文字蒙版层
int editorSeverCurveAtAnchor(int curveIdx, int anchorIdx);

// (#2855) 合并控制点(拖拽吸附目标停留1秒触发): overlay曲线展开序
// src(srcCurve/srcAnchor=拖动锚点)→dst(dstCurve/dstAnchor=吸附目标)。
// 自合并: 层内直改(结果1替换+结果2紧随插入, open/isRect修正, 矢量样式
// 继承); 跨曲线/跨线框: 合并结果写源(前者)层曲线("参数用前者"/"不同
// 图层合并到前者图层"), 目标曲线移除(单有效曲线层删层+调色关联转移
// 源层=继承关联, 多曲线层删对应曲线)。层=权威直接改层+
// syncOverlayFromCurveLayers+pending统一历史(undo/redo生效)。
// 作用域: 源/目标曲线均须"已选中且未锁定"非文字蒙版线框图层(#2778口径)。
// 返回: 1=两曲线并一 2=两线框并一 3=自合并 4=自合并退化整条删除
// 0=拒绝(开闭混合/端点非首尾) -1=曲线定位失败 -2=作用域/锁定/删层被拒
int editorMergeControlPoints(int srcCurve, int srcAnchor, int dstCurve,
                             int dstAnchor);

// (#2791/#13681) 图层行内改名: 图层面板目标行的名字文本变输入框(Enter/失焦=确定,
// Esc=取消; 重名自动追加数字后缀)。layerIdx=-1 → 当前活动层; 目标无效则忽略
void editorBeginLayerRename(int layerIdx = -1);

// (#15387/#15524) 打开"文本编辑面板"独立窗口(语法高亮+行号)编辑指定名字的文件级
// 「文本」或「文本文件」条目(如 startup.lua / a.json)。找到→置 ui.textEditIdx 并在
// 元数据面板渲染循环中弹窗; 找不到→false。rpc meta.edit 转发至此。
bool editorOpenMetaTextEditor(const std::string& name);

// (#15524/#15525风主令) 元数据条目分类: 「文本文件」是一种文件(名称带 json/lua/txt 等
// 文本扩展名, 含 .fcc 内部条目), 不是「文本」。返回 0=文本 / 1=文本文件 / 2=文件(音频、
// 其它二进制)。UI 三分门别类与 rpc meta.cats 共用此判定。
int editorMetaCategoryOf(const std::string& name, const std::string& type);

// (#15445) 元数据文本编辑面板本帧是否持有键盘焦点 — Ctrl+F 归面板查找,
// 全局"打开文件位置"热键须让路(image_ops.cpp 判定)。
bool editorMetaPanelFocused();

// (#15445) 文件级元数据文本编辑面板状态快照(rpc meta.panel 自动化验收):
// open=面板打开, focused=本帧持焦, findOpen=查找区展开, matches=命中数(-1=未查),
// langSel=高亮语言档(codeedit::Lang 枚举值), editIdx=打开条目下标(-1=无),
// textFileCatOpen=「文本文件」类别展开态。
void editorMetaPanelState(bool& open, bool& focused, bool& findOpen,
                          int& matches, int& langSel, int& editIdx, bool& textFileCatOpen);

// (#15445) 写入文件级编辑面板状态(rpc meta.panel 驱动自动化验收: 无键鼠也能展开
// 查找/替换区并验证布局)。find=查找串(置空=清除), lang=高亮语言档(-1=不改),
// textOpen=「文本」类别展开态(-1=不改), textFileOpen=「文本文件」类别展开态(-1=不改;
// 内部条目与 json/lua 条目都在该类别内), metaHeader=「元数据」折叠头展开态(-1=不改)。
void editorMetaPanelSet(bool findOpen, bool replaceOpen, const std::string& find, int lang,
                        int textOpen = -1, int metaHeader = -1, int textFileOpen = -1);

// (#15457) 打开 .fcc 内部条目(".fcc.json"/".fcc.history.json")编辑面板并载入全文
// (可编辑, 改动即时写回容器)。rpc meta.panel openInternal 自动化验收用; 无效→false。
bool editorMetaInternalOpen(const std::string& entryName);

// (#15458) 清空 .fcc 内部条目(writeFcp*("")=从容器移除该条目), 与「删除」按钮同路径。
// rpc meta.panel deleteInternal 自动化验收用; 无效→false。
bool editorMetaInternalDelete(const std::string& entryName);

// (#15457/#15524) 内部条目编辑面板状态快照(rpc meta.panel): textCategoryOpen=内部条目所在
// 「文本文件」类别展开(条目行可见), panelOpen=编辑面板打开, entry=打开的条目名,
// size=缓冲字节数, dirty=有未写回改动。
void editorMetaInternalState(bool& textCategoryOpen, bool& panelOpen, std::string& entry,
                             int& size, bool& dirty);

// (#15457) 模拟内部条目编辑(rpc meta.panel simIntEdit): 面板打开时把 text 写入缓冲并
// 走与真实编辑完全相同的写回路径(writeFcpMetadata/writeFcpHistory)。未打开→false。
bool editorMetaSimulateIntEdit(const std::string& text);

// (#15478风主令) 触发底部「保存」按钮语义: 打开的文本条目面板/内部条目面板写回宿主
// (条目内容或 .fcc 容器)并关闭。rpc meta.panel save=1 自动化验收用; 无面板→false。
bool editorMetaSavePanel();

// (#15478风主令) 触发面板查找/替换动作(rpc meta.panel action=findNext/findPrev/
// replaceOne/replaceAll/format): 与「上一个/下一个/替换/全部替换」按钮同路径(在编辑器
// 渲染之后执行)。无打开面板或无效动作 → false。
bool editorMetaRunAction(const std::string& action);

// (#15478风主令) 写入替换串(rpc meta.panel repl=…): 与查找框同语义(自动化无需键鼠验收
// 替换)。无打开面板 → false。
bool editorMetaSetRepl(const std::string& repl);

// (#15478风主令) 查找/替换结果快照(rpc meta.panel): matches=命中数(-1=未查), curMatch=
// 当前命中序号(0=未定位), selStart/selEnd=选区字节偏移(-1=无), caretLine/caretCol=光标。
void editorMetaFindState(int& matches, int& curMatch, int& selStart, int& selEnd,
                         int& caretLine, int& caretCol);

// (#2820/#14009-1) overlay曲线(展开序)是否属于矢量图线框图层(隐藏原线框折线用)
bool editorCurveOverlayIsVector(int overlayCurveIdx);
// (#2820/#14009-6) Tab/Shift+Tab归编辑器判定: 编辑器激活+overlay可见+悬停线框
// 控制点+目标层可编辑+无弹出菜单/文本输入焦点 (WndProc在ImGui处理前调用)
bool editorWantsTabKey();
// (#14093风主令) 编辑器模式Tab完全拦截不入ImGui(去除面板输入焦点切换)
bool editorTabBlockImGui();
// (#2820/#14009-3) Shift+左键矢量渐变填充: 画布拖动两点=渐变控制点(起点色=前景/
// 终止色=背景)。Press=按下沿(mx,my屏幕坐标,true=已消费进入拖拽); DragActive=
// 拖拽进行中(释放时Release应用); Cancel=面板/异常路径取消不应用
bool editorVectorGradientPress(float mx, float my);
bool editorVectorGradientDragActive();
void editorVectorGradientRelease();
void editorVectorGradientCancel();

// (#2830) 绑定线框: 画笔工具+绑定模式下点击线框锚点, 切换该线框边线与
// 当前画笔的绑定(绑定=边线参数实时跟随画笔; overlayCurveIdx=overlay展开序,
// 由input_handler锚点命中时调用)。返回false=目标无效未处理
bool editorToggleBrushBoundEdge(int overlayCurveIdx);
// (#3006/#15281风主令 msg#15283改述) 画笔标签页激活时**点击**(左键按下→未移动
// →抬起, 位移≤dragThreshold)矢量图线框/曲线控制点: 把该线框边线参数设为当前
// 画笔参数(与历史画笔应用同口径; 绑定模式不拾取, 保持#2830切换绑定语义)。
// overlayCurveIdx=overlay展开序, input_handler抬起帧调用(按下沿仅登记待拾)。
// 返回false=目标非矢量层/无边线数据/参数无变化(不影响锚点拖拽)
bool editorPickBrushFromEdge(int overlayCurveIdx);
// (#2830) 标准形式层名判定(前缀+纯数字)与矢量图/线框自动命名(i18n前缀)
// — UI切换按钮与editor_rpc(vector_set/vector_bind)共用同一改名语义
bool isStdLayerName(const char* prefix,const std::string& name);
std::string nextVectorLayerName(const EditorContext& ctx,bool toVector);

// (#2947) 文本图层 UI/RPC 共用入口:
// editorTextRebakeLayer=重排+重烘焙像素缓存; editorTextFocusItem=聚焦文本框并把
// 其参数同步到"文本"面板; editorTextCreateItem=画布位置新建文本框(无选中文本层
// 时新建文本图层并选中)。均要求编辑器激活。
void editorTextRebakeLayer(Layer* l);
bool editorTextFocusItem(int layer, int item);
bool editorTextCreateItem(float cx, float cy, int& outLayer, int& outItem);
// (#2951) 键入直通编辑: 焦点文本框有效时消费 io.InputQueueCharacters +
// 导航键(Backspace/Delete/Home/End/Left/Right/Enter)写入 TextItem.text 并
// 重烘焙(零 imgui 窗口); txDrawCaret=画布光标闪烁竖线(唯一新增绘制)。
void editorTextInputTick(EditorContext& ctx);
void editorTextDrawCaret(EditorContext& ctx, ImDrawList* dl);

// (#2830) 矢量图画笔笔迹收尾: 笔迹承载层转矢量曲线, 向下合并到
// 矢量线框图层(strokeLayer=已实时矢量渲染的笔迹层; pts=画布像素笔迹点,
// pressures=对应控制点压力#14519 — 喷枪原始点锚点承载叠加/压感笔笔压)
// (#2896风主令#14692/#14693) 绘制结束统一执行**通用控制点合并**: 密集采样点
// (每≥2px一个)→稀疏贝塞尔锚点(几何RDP拟合+压力可插值性判据), 所有画笔共用;
// 像素模式不走此链(不合并)
// (#14072-2) useBgColor=右键笔画: 边线色用当前背景色(透明度=背景色alpha);
// bindBrush=true=新笔画默认绑定当前画笔(#2862: 绑定线框勾选时)
// (#2895/#14683/#14685风主令) closeMode: 0=首尾相接自动判定 / 1=线框终化(右键功能
// =线框: 与画线框同一条成形口径终化为闭合曲线, 圆/椭圆识别) / 2=Alt非闭合 /
// 3=Ctrl矩形(笔迹bbox→4角直角闭合); strokeDurationSec=起笔到释放时长(快速弧识别)
void editorFinishVectorStroke(Layer* strokeLayer,
                              const std::vector<std::pair<float,float>>& pts,
                              const std::vector<float>& pressures,
                              bool bindBrush = false, bool useBgColor = false,
                              int closeMode = 0, double strokeDurationSec = 0.0);

// (#2862) 历史画笔(会话期, 画笔标签页笔迹下方可折叠类别):
// 保存时画布当前使用的矢量画笔入FIFO队列(editorSaveToPathAsync调用)
void editorBrushHistoryRecordSave();
// (#2862) 历史画笔20秒规则tick: 实际绘画使用且参数保持20秒未修改→入队
// (renderEditorPanels每帧调用)
void editorBrushHistoryTick();

// (#14332) 矢量图线框/曲线拖拽预览: 当前画笔单个dab的GPU渲染纹理
// (与实际笔迹同一paintDabs路径, 含形状/硬度/透明度; 按
// shape/颜色/硬度/透明度指纹缓存)。返回null=GPU不可用(调用方回退圆形)
ImTextureID editorDabIconTexture(int shape, const uint8_t col[4],
                                 float hardness, float opacity);

// (#14072-1) 笔迹dab放置核心(状态可注入): 矢量边线渲染与像素笔迹复用
// 同一放置流程(间距/透明度/喷枪语义完全一致)。stLocal=null用绘画全局
// 间距状态(进行中笔迹跨帧一致), 否则用调用方局部状态; idleAccum=false
// 供静态渲染(喷枪不按时间累积)。追加不清空dabX/dabY(调用方控制)
struct StrokeDabState { float remDist = 0.f; float accumDabs = 0.f; };
void strokeComputeDabsCore(float lx, float ly, float cx, float cy, float radius,
                           int shape, float opacity, float flow, bool idleAccum,
                           StrokeDabState* stLocal,
                           std::vector<float>& dabX, std::vector<float>& dabY,
                           float& dabOpacity, float spacingOverride = 0.f);

// (#14072-2) 最近一次overlay曲线由右键画出(input_handler按下处置位,
// 建层时读取: 右键线框=背景色): true=右键
extern bool editorCurveDrawnWithRmb;

// (#2830第九批风主令) 进入编辑模式清除dirty标记: 布防一次性清除,
// 加载完成后的前几帧统一清backupDirty/dirtyCount(加载期任何置脏
// —对账/蒙版重建/锚点回写等— 均视为初始化, 不算未保存修改)
void editorArmEnterDirtyClear();

// (#14072-2) input_handler锚点命中消费本次LMB按下(绑定切换/锚点拖拽)时
// 置位(单帧, input_handler先于editor_ui帧执行); editor_ui读后即清并
// latch到释放 — 锚点按下的整个按住期间编辑工具不起笔迹
void editorNotifyAnchorLmbConsumed();

// (#2820/#14018风主令) 矢量线框渐变控制点随几何变换同步(与curveAnchors同公式):
// 图层编辑tab缩放/旋转/翻转、全图旋转90°/水平翻转、curve_transform RPC共用;
// overlay曲线定位版供input_handler整条拖动/右键旋转逐帧调用
void editorGradPointsTranslate(Layer& l, float dx, float dy);
void editorGradPointsScale(Layer& l, float factor);
void editorGradPointsRotateCenter(Layer& l, float rad, float aspect);
void editorGradPointsFlip(Layer& l, bool horizontal);
void editorGradPointsRotate90(Layer& l);
void editorCurveGradTranslate(int overlayCurveIdx, float dx, float dy);
void editorCurveGradRotateAround(int overlayCurveIdx, float cxN, float cyN,
                                  float dAng);
// (#2879) overlay曲线绕归一化轴心(cxN,cyN)按factor等比缩放: 渐变控制点
// 同步(滚轮缩放线框时与锚点绕同轴心同系数, 填充与线框绑定不漂移)
void editorCurveGradScaleAround(int overlayCurveIdx, float cxN, float cyN,
                                float factor);

// 当前选区GPU纹理(RGBA, A=强度0-255; 缓存, selection.version失效重建;
// 无选区=INVALID_TEX)。(#2740) 范围蒙版GPU管线共用(editor_paint剪贴板路径)
render::TexHandle getSelectionTexture();

// (#2735任务4) 线框变形浮动副本查询(renderEditorLayers图层循环调用):
// Ctrl+线框编辑会话激活且l为目标图层时返回浮动副本纹理(直乘格式,
// 紧随目标层上方实时渲染), 无会话/非目标=INVALID_TEX
render::TexHandle editorWarpFloatTex(const Layer* l);

// ============================================================================
// 编程绘画接口 (RPC/大模型远程绘画) — 与鼠标绘画同一GPU paintDabs路径
// 仅主线程调用(editor_rpc经mainThreadSync路由)
// ============================================================================
struct ProgStrokeParams {
    float size = 20.f;            // 笔刷直径(画布像素)
    float hardness = 0.8f;
    float opacity = 1.f;
    uint8_t color[4] = {255, 255, 255, 255};
    int shape = 0;                // 0圆 1书法 2喷枪 3扁平
    bool eraser = false;          // 橡皮擦(alpha擦除)
};
// 沿点列画完整笔画; layerIdx<0=自动作用于选中的未锁定像素图层(需求#2734-4/5)
// pts=画布像素坐标; outBBox[4]=变化包围盒(minX,minY,maxX,maxY 画布像素)
// 返回目标图层索引, 失败=-1
int editorPaintStrokeProg(const std::vector<std::pair<float, float>>& pts,
                          const ProgStrokeParams& p, int layerIdx,
                          float outBBox[4]);
}
