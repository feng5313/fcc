// ============================================================================
// fcc Photo Editor — UI (Rewritten 2026-08-09: 非全屏吸附面板模式)
//
// 架构变更:
// - 放弃全屏编辑模式，面板直接在renderFrame()内渲染
// - 左面板(编辑面板): 工具+属性+调色滤镜，吸附图片左边缘
// - 右面板(图层面板): 缩略图+状态按钮，吸附图片右边缘
// - 画布交互直接在图片显示区域(g_viewer坐标)
// - 右键弹编辑菜单(不再拖动平移)
// - 无独立ImGui帧管理，由renderFrame()统一管理
// ============================================================================
#define IMGUI_DEFINE_MATH_OPERATORS
#include <array>
#include "editor_ui.h"
#include "editor.h"
#include "editor_paint.h"
#include "editor_history.h"
#include "code_editor.h"      // (#15387) 元数据文本条目语法高亮编辑器(lua/json)
#include "../color_popup.h"   // ColorPopupExternal4
#include "../viewer.h"
#include "../config.h"
#include "../i18n.h"
#include "../settings_ui.h"
#include "../curve.h"
#include "../font_registry.h"
#include "../input_handler.h"  // (#2880) deleteCtrlPointWarpCursor 删点鼠标吸附
#include "imgui.h"
#include "imgui_internal.h"
#include "../ui_tooltip.h"  // uiTip: 悬浮提示自动换行(#2829)
#include "../render_backend.h"
#include "../panel_snap.h"  // psnap 统一面板吸附管理器 (#2603)
#include "../keybind_system.h"
#include "../image_ops.h"
#include "../zoom_step.h"  // 滚轮缩放像素步进(Shift=1显示像素)
#include "../ui_theme.h"   // uiPx 面板自适应字号缩放
#include "../ui_slider.h"  // 统一滑条控件(#2679): 微调步进=10幂 + 数值归整到步进倍数
#include "../avif_codec.h" // AV1扩展检测(hwAv1ExtMissing)
#include "../plugins/plugin_host.h"  // (#15149) isEditProviderExt: 插件可写回源格式(PDF)默认类型
#include "../log.h"        // dbgPrint
#include "../platform_time.h"  // platformGetTime(光标绘制时刻诊断)
#include "../compat.h"     // kFcpFormatVersion(只读提示 tooltip)
#include "../fcp_crypto.h"      // (#3038) 加密体系: 面板设定密码/只读开关/图层密钥槽
#include "../fcp_password_ui.h" // (#3038) 密码对话框(解锁/设定密码)
#include "../str_convert.h" // (#3036/#15374) fcc::utf8ToPath: 内部条目区mtime缓存
#include "../clipboard_util.h" // 系统剪贴板(跨fcc进程图像复制/粘贴)
#include "../platform_win32.h" // (#2952 R5) fccImeFollowTextEdit(画布文本直编 IME 驱动)

#include "../dx11_context.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"
extern "C" void* dx11GetTextureSRV(uint32_t);
static ImTextureID toImTex(uint32_t h){return h?(ImTextureID)dx11GetTextureSRV(h):(ImTextureID)nullptr;}

#ifdef _WIN32
#include <windows.h>
#include <commdlg.h>
#include "../pointer_input.h" // ptrinput::penPressure 压感笔
#endif
#include <algorithm>
#include <map>       // (#15099-1) s_pendingPgVis/s_pendingPgLock 图标点击意图表
#include <iterator>  // (#15099-3) make_move_iterator 整页块移动
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>    // 元数据导入/导出文件读写
#include <chrono>     // 目标文件基线mtime
#include <thread>     // 文件对话框独立线程
#include <mutex>      // 元数据导入队列
namespace fs=std::filesystem;

namespace editor {

// GPU反色光标全局状态 (由handleCanvasInteraction设置, drawEditorCursorGPU读取)
EditorCursorState g_cursorState;

// 编辑器专用贝塞尔曲线集 (与物体区域曲线分离)
// enterEditor时设置g_overlay.activeCurveOverride指向此向量
// exitEditor时清除override
static std::vector<BezierCurve> s_editorCurves;

// 曲线mask脏标志: 文件作用域, 供renderRightPanel可见性切换设置
static bool s_curveMaskDirty=true;
// 曲线计数(跨帧状态): 文件作用域, 供enter/exit reset
static int s_lastTotalCurves=0;
// (#2759) 参与层结构对账基线(上帧签名/总数): 文件作用域, 供enter/exit reset
static uint64_t s_prevPartSig=0;
static int s_prevPartTotal=0;
// 待push曲线历史: overlay曲线被修改(控制点增删/移动/菜单操作)后置true,
// 由per-frame curve-layer sync回写图层锚点+mask重建完成后统一push统一历史
// (push时机必须在sync之后: 保证快照中overlayCurves与curveAnchors一致)
// 拖拽进行中不push(条件挡住), 拖拽释放帧/下一帧消费
static bool s_pendingCurveHistory=false;

// (#2830第九批风主令) 进入编辑模式清除dirty标记(布防帧数, 加载完成后逐帧消费)
static int s_enterDirtyClearArmed=0;
void editorArmEnterDirtyClear(){ s_enterDirtyClearArmed=3; }

// (#2735任务4) Ctrl+线框编辑 → 纯GPU同步变换选中非锁定像素图层内容:
// 风主钦定浮动副本架构: 会话起始=起始锚点+图层纹理GPU快照(预乘化)+
// 独立浮动副本RT; 拖拽期间每帧只重算浮动副本(mode0, 原图层纹理零写入
// =线框外像素绝不改变, 每帧从快照整帧重算零累积), 浮动副本紧随目标层
// 上方实时显示; 松开Ctrl=编辑结束(无等待), 单次合并(mode1: 旧区清成全
// 透明空洞+变形内容落位)写回图层纹理→异步回读落地pixels供undo/保存。
// 换曲线或锚点数变化=重启基线; undo恢复=丢弃会话不合并。
// 曲线历史push由既有pending机制负责(等待在飞回读落地后push)。
struct CurveWarpSession {
    bool active = false;
    Layer* curveLayer = nullptr;
    int curveIdx = -1;
    size_t anchorCount = 0;
    std::vector<float> srcAnchors;  // 旧锚点(画布像素坐标, MLS的Q)
    std::vector<float> polyOld;     // 旧线框多边形采样点(画布像素, 闭合)
    std::vector<Layer*> targets;    // 选中非锁定像素图层(会话起始捕获)
    std::vector<uint32_t> snapTex;  // 起始GPU快照(render::TexHandle, 预乘化)
    std::vector<std::array<float,6>> l2c, c2l; // 图层本地↔画布仿射(会话冻结)
    int bx0=0, by0=0, bx1=-1, by1=-1; // 会话union bbox(画布像素, 合并/回读用)
    double lastWarpT = 0;
    // 浮动副本(每帧mode0重算+实时显示; 结束mode1合并落位)
    std::vector<uint32_t> floatTex; // 浮动副本RT(直乘, renderMesh直接采样)
    bool warped = false;            // 本会话发生过变形帧(无则结束免合并)
    std::vector<float> dstA, polyNew; // 最后变形帧参数(结束合并复用)
    int useSimFlag = 0;
    float simCSx=0,simCSy=0,simCDx=0,simCDy=0,simK=1,simC=1,simS=0,featherPx=0;
    int fbx0=0, fby0=0, fbx1=-1, fby1=-1; // 浮动副本显示脏区(画布px, 逐帧union)
};
static CurveWarpSession s_warp;

// (#2735任务4) 浮动副本查询(renderEditorLayers图层循环调用): Ctrl+线框
// 编辑会话激活且l为目标图层时返回浮动副本纹理(紧随目标层上方渲染),
// 否则INVALID_TEX。原图层纹理编辑期间零写入(线框外像素绝不改变)。
render::TexHandle editorWarpFloatTex(const Layer* l) {
    if (!s_warp.active || !s_warp.warped || !l) return render::INVALID_TEX;
    for (size_t t = 0; t < s_warp.targets.size(); t++)
        if (s_warp.targets[t] == l && t < s_warp.floatTex.size())
            return (render::TexHandle)s_warp.floatTex[t];
    return render::INVALID_TEX;
}

static void curveWarpSessionEnd(bool merge = true); // 实现在PendingStroke定义后(结束需入队异步回读)

static void bakeAdjustForEditGPU(Layer* l); // 定义在invalidateAdjustBaseline后
static void layerWarpAffine(const Layer* l, float outL2C[6], float outC2L[6]);

// 以当前锚点为基线开启会话: 图层纹理GPU快照(copyTexture)+调色GPU烘焙
// (清参数+失效基线, 纹理即真实内容; pixels延迟到会话结束异步回读同步)
static void curveWarpSessionBegin(Layer* cl, int ci,
                                  const std::vector<Layer::CurvePt>& src,
                                  bool isRect, double nowT) {
    auto& ctx = editorCtx();
    curveWarpSessionEnd();
    if (src.size() < 3) return;
    auto* B = render::g_backend;
    if (!B) return;
    for (int idx : ctx.getSelectedIndices()) {
        if (idx < 0 || idx >= (int)ctx.layers.size()) continue;
        Layer* t = ctx.layers[idx].get();
        if (!t || t->isCurveLayer || t->isMaskLayer || t->locked) continue;
        if (t->w <= 0 || t->h <= 0) continue;
        // GPU画布补齐期底图纹理即内容(texHandle自有), 不要求CPU pixels就绪
        if (t->texHandle == 0) {
            if (t->pixels.empty()) continue;   // 纹理与像素都无: 跳过
            t->uploadTexture();                // 常规图层首帧上传
            if (t->texHandle == 0) continue;
        }
        bakeAdjustForEditGPU(t);
        // 快照预乘化: 预乘域bilinear重采样颜色纯净(半透明边缘AA只衰减
        // alpha, 不混入透明邻域(0,0,0)颜色成杂边); 失败回退直乘拷贝
        // (warp按预乘采样直乘数据, 不透明内容零差异, 退化可用)
        render::TexHandle snap = B->createStagingTexture(t->w, t->h);
        if (snap == render::INVALID_TEX) continue;
        if (!B->premulTexture(snap, (render::TexHandle)t->texHandle, t->w, t->h))
            B->copyTexture(snap, (render::TexHandle)t->texHandle);
        // 浮动副本RT: 拖拽期间每帧重算+实时显示, 原图层纹理零写入
        render::TexHandle fl = B->createStagingTexture(t->w, t->h);
        if (fl == render::INVALID_TEX) { B->destroyTexture(snap); continue; }
        s_warp.targets.push_back(t);
        s_warp.snapTex.push_back(snap);
        s_warp.floatTex.push_back(fl);
        float a[6], b[6];
        layerWarpAffine(t, a, b);
        s_warp.l2c.emplace_back(); memcpy(s_warp.l2c.back().data(), a, sizeof(a));
        s_warp.c2l.emplace_back(); memcpy(s_warp.c2l.back().data(), b, sizeof(b));
    }
    if (s_warp.targets.empty()) return;
    s_warp.active = true;
    s_warp.curveLayer = cl;
    s_warp.curveIdx = ci;
    s_warp.anchorCount = src.size();
    int cw = ctx.canvasW, ch = ctx.canvasH;
    s_warp.srcAnchors.clear();
    s_warp.srcAnchors.reserve(src.size() * 2);
    for (auto& p : src) { s_warp.srcAnchors.push_back(p.x * cw); s_warp.srcAnchors.push_back(p.y * ch); }
    std::vector<ImVec2> oldA;
    oldA.reserve(src.size());
    for (auto& p : src) oldA.push_back({p.x, p.y});
    std::vector<ImVec2> sampled = sampleClosedCurve(oldA, 8, isRect);
    s_warp.polyOld.clear();
    s_warp.polyOld.reserve(sampled.size() * 2);
    for (auto& q : sampled) { s_warp.polyOld.push_back(q.x * cw); s_warp.polyOld.push_back(q.y * ch); }
    s_warp.bx0 = 0; s_warp.by0 = 0; s_warp.bx1 = -1; s_warp.by1 = -1;
    s_warp.warped = false;
    s_warp.dstA.clear();
    s_warp.polyNew.clear();
    s_warp.useSimFlag = 0;
    s_warp.simK = 1; s_warp.simC = 1; s_warp.simS = 0;
    // 浮动副本显示脏区初值=基线多边形范围(首帧位移后旧位置需刷新)
    s_warp.fbx0 = 0; s_warp.fby0 = 0; s_warp.fbx1 = -1; s_warp.fby1 = -1;
    for (size_t i = 0; i + 1 < s_warp.polyOld.size(); i += 2) {
        float px = s_warp.polyOld[i], py = s_warp.polyOld[i + 1];
        if (s_warp.fbx1 < s_warp.fbx0) { s_warp.fbx0=(int)px; s_warp.fby0=(int)py; s_warp.fbx1=(int)px; s_warp.fby1=(int)py; }
        else {
            s_warp.fbx0 = std::min(s_warp.fbx0, (int)px); s_warp.fby0 = std::min(s_warp.fby0, (int)py);
            s_warp.fbx1 = std::max(s_warp.fbx1, (int)px); s_warp.fby1 = std::max(s_warp.fby1, (int)py);
        }
    }
    s_warp.lastWarpT = nowT;
}

// 进入/退出编辑器曲线模式 (供editor.cpp调用)
// 完全隔离编辑器曲线数据与看图模式overlay状态
static bool s_savedOverlayVisible = false; // 看图模式的overlay.visible备份
static bool s_hasSavedOverlay = false;

void editorEnterCurveMode() {
    // 保存看图模式的overlay状态
    s_savedOverlayVisible = g_overlay.visible;
    s_hasSavedOverlay = true;
    s_editorCurves.clear();
    g_overlay.activeCurveOverride = &s_editorCurves;
    g_overlay.resetInteraction();
    s_curveMaskDirty = true;
    s_lastTotalCurves = 0;
    s_prevPartSig = 0;        // (#2759) 参与集结构基线重置
    s_prevPartTotal = 0;
    s_pendingCurveHistory = false;
    curveWarpSessionEnd(false); // (#2735) 像素变形会话复位(不合并)
    clearHistory(); // 统一历史, 清空
}
void editorExitCurveMode() {
    g_overlay.activeCurveOverride = nullptr;
    s_editorCurves.clear();
    g_overlay.resetInteraction();
    // 恢复看图模式的overlay状态 (不残留编辑器的影响)
    if (s_hasSavedOverlay) {
        g_overlay.visible = s_savedOverlayVisible;
        s_hasSavedOverlay = false;
    }
    clearHistory(); // 统一历史, 清空
    // 重置编辑器曲线同步的static状态
    s_curveMaskDirty = true;
    s_lastTotalCurves = 0;
    s_prevPartSig = 0;        // (#2759) 参与集结构基线重置
    s_prevPartTotal = 0;
    s_pendingCurveHistory = false;
    curveWarpSessionEnd(false); // (#2735) 像素变形会话复位(图层即将销毁, 不合并)
}


// 从curve图层锚点重建eraseMask(正相并集/反相挖孔)与编辑选区。
// (#2749风主令#13485) 原消费点在handleCanvasInteraction的inBlockedPanel短路之后,
// 面板操作(图层编辑滑条/翻转按钮)期间鼠标在面板上→短路return→蒙版永不重建,
// 调色范围停旧位(鼠标移回画布才恢复)。抽出为独立函数, 由syncOverlayFromCurveLayers
// 末尾即时调用(面板路径同帧生效), 画布锚点拖动路径仍走原s_curveMaskDirty消费点。
static void rebuildCurveMasksFromAnchors();

// (#2759/#13506风主裁决) 线框图层参与 overlay 的谓词: **仅 visible**
// (可见性唯一作用=图层内容是否显示; 选中不再使隐藏线框继续显示锚点/轮廓 —
// 旧实现 visible||选中 导致"选中的线框层隐藏后线框还显示着")。
// 编辑范围等功能语义不变: 选区/画笔范围仍由选中线框派生(含隐藏,
// rebuildCurveMasksFromAnchors的selLayers; buildRangeMaskRT按选中集)。
// overlay 曲线顺序 = 图层索引升序, 所有索引映射点共用此谓词。
static bool curveLayerActive(const EditorContext&ctx,int i){
    const Layer* l=ctx.layers[i].get();
    // (#14960 规则5) 页归属文档只有当前归宿页(选中首页)的线框层参与 overlay 与
    // 线框编辑 — 其他页图层数据照常持久化/写回(mask重建不受影响)
    // (#15184) 组隐藏(组级)整组不参与, 同编辑画布渲染口径
    return l&&l->isCurveLayer&&l->visible&&layerOnDisplayPage(ctx,l)&&
           groupOnDisplay(ctx,l);
}

// 前向声明(定义在后): 线框图层→overlay曲线重建
static void syncOverlayFromCurveLayers();

// (#2820/#13997) 曲线有效性统一口径: 闭合线框需≥3锚点, 非闭合曲线(Alt画线)≥2即成立。
// overlay↔图层对账的所有计数/清理点必须共用此口径, 否则结构错位(#2759教训)。
static bool layerCurveValid(const Layer* l, size_t ci){
    size_t n=(ci<l->curveAnchors.size())?l->curveAnchors[ci].size():0;
    bool open=(ci<l->curveOpen.size())?(l->curveOpen[ci]!=0):false;
    return open?(n>=2):(n>=3);
}
static bool overlayCurveValid(const BezierCurve& c){
    return c.open?(c.anchors.size()>=2):(c.anchors.size()>=3);
}

// (#2820/#13997) overlay悬停曲线 → (线框图层索引, 层内曲线索引) — 展开口径与
// syncOverlayFromCurveLayers/editorCurveScopeMask一致(visible线框层升序×层内有效曲线序)
static bool hoveredCurveTarget(int hoverIdx,int& outLayer,int& outCurve){
    auto&ctx=editorCtx();
    outLayer=-1;outCurve=-1;
    if(hoverIdx<0)return false;
    int oi=0;
    for(int li=0;li<(int)ctx.layers.size();li++){
        Layer*l=ctx.layers[li].get();
        if(!l||!curveLayerActive(ctx,li))continue;
        for(size_t ci=0;ci<l->curveAnchors.size();ci++){
            if(!layerCurveValid(l,ci))continue;
            if(oi==hoverIdx){outLayer=li;outCurve=(int)ci;return true;}
            oi++;
        }
    }
    return false;
}

// (#2820) 层内曲线附属数据与锚点数对齐(样式/非闭合标记一一对应)
static void alignCurveMeta(Layer& l){
    if(l.curveStyles.size()<l.curveAnchors.size())l.curveStyles.resize(l.curveAnchors.size());
    if(l.curveOpen.size()<l.curveAnchors.size())l.curveOpen.resize(l.curveAnchors.size());
}

// ── (#2820/#14018风主令) 矢量线框渐变控制点(gx1..gy2, 画布归一化坐标)随几何变换同步 ──
// 与curveAnchors各变换点严格同公式, 保证填充与线框绑定不漂移
void editorGradPointsTranslate(Layer& l,float dx,float dy){
    for(auto& st:l.curveStyles){
        st.gx1+=dx;st.gy1+=dy;st.gx2+=dx;st.gy2+=dy;
    }
}
void editorGradPointsScale(Layer& l,float factor){   // 绕(0.5,0.5)等比缩放
    for(auto& st:l.curveStyles){
        st.gx1=0.5f+(st.gx1-0.5f)*factor;st.gy1=0.5f+(st.gy1-0.5f)*factor;
        st.gx2=0.5f+(st.gx2-0.5f)*factor;st.gy2=0.5f+(st.gy2-0.5f)*factor;
    }
}
void editorGradPointsRotateCenter(Layer& l,float rad,float aspect){   // 绕(0.5,0.5)旋转(宽高比补偿)
    float c=std::cos(rad),s=std::sin(rad);
    for(auto& st:l.curveStyles){
        float dx=(st.gx1-0.5f)*aspect,dy=st.gy1-0.5f;
        st.gx1=0.5f+(dx*c-dy*s)/aspect;st.gy1=0.5f+dx*s+dy*c;
        dx=(st.gx2-0.5f)*aspect;dy=st.gy2-0.5f;
        st.gx2=0.5f+(dx*c-dy*s)/aspect;st.gy2=0.5f+dx*s+dy*c;
    }
}
void editorGradPointsFlip(Layer& l,bool horizontal){   // h: x=1-x / v: y=1-y
    for(auto& st:l.curveStyles){
        if(horizontal){st.gx1=1.f-st.gx1;st.gx2=1.f-st.gx2;}
        else{st.gy1=1.f-st.gy1;st.gy2=1.f-st.gy2;}
    }
}
void editorGradPointsRotate90(Layer& l){   // 顺时针90°: (u,v)->(1-v,u) (画布宽高互换)
    for(auto& st:l.curveStyles){
        float u=st.gx1;st.gx1=1.f-st.gy1;st.gy1=u;
        u=st.gx2;st.gx2=1.f-st.gy2;st.gy2=u;
    }
}
// overlay曲线整条平移(归一化delta): 其层内样式渐变控制点同步(编辑器模式)
void editorCurveGradTranslate(int overlayCurveIdx,float dx,float dy){
    auto&ctx=editorCtx();
    int li=-1,ci=-1;
    if(!hoveredCurveTarget(overlayCurveIdx,li,ci))return;
    if(li<0||li>=(int)ctx.layers.size())return;
    Layer*l=ctx.layers[li].get();
    if(!l||!l->isCurveLayer)return;
    alignCurveMeta(*l);
    if(ci>=(int)l->curveStyles.size())return;
    auto& st=l->curveStyles[ci];
    st.gx1+=dx;st.gy1+=dy;st.gx2+=dx;st.gy2+=dy;
}
// overlay曲线绕归一化轴心(cxN,cyN)旋转dAng: 渐变控制点同步(与锚点屏幕系旋转等价:
// 画布等距空间(x*W,y*H)绕轴心旋转)
void editorCurveGradRotateAround(int overlayCurveIdx,float cxN,float cyN,float dAng){
    auto&ctx=editorCtx();
    int li=-1,ci=-1;
    if(!hoveredCurveTarget(overlayCurveIdx,li,ci))return;
    if(li<0||li>=(int)ctx.layers.size())return;
    Layer*l=ctx.layers[li].get();
    if(!l||!l->isCurveLayer||ctx.canvasW<=0||ctx.canvasH<=0)return;
    alignCurveMeta(*l);
    if(ci>=(int)l->curveStyles.size())return;
    auto& st=l->curveStyles[ci];
    float W=(float)ctx.canvasW,H=(float)ctx.canvasH;
    float c=std::cos(dAng),s=std::sin(dAng);
    float ax=(st.gx1-cxN)*W,ay=(st.gy1-cyN)*H;
    st.gx1=cxN+(c*ax-s*ay)/W;st.gy1=cyN+(s*ax+c*ay)/H;
    ax=(st.gx2-cxN)*W;ay=(st.gy2-cyN)*H;
    st.gx2=cxN+(c*ax-s*ay)/W;st.gy2=cyN+(s*ax+c*ay)/H;
}
// (#2879) overlay曲线绕归一化轴心(cxN,cyN)按factor等比缩放: 渐变控制点同步
// (与锚点绕同轴心同系数缩放严格同公式, 保证填充与线框绑定不漂移)
void editorCurveGradScaleAround(int overlayCurveIdx,float cxN,float cyN,
                                float factor){
    auto&ctx=editorCtx();
    int li=-1,ci=-1;
    if(!hoveredCurveTarget(overlayCurveIdx,li,ci))return;
    if(li<0||li>=(int)ctx.layers.size())return;
    Layer*l=ctx.layers[li].get();
    if(!l||!l->isCurveLayer)return;
    alignCurveMeta(*l);
    if(ci>=(int)l->curveStyles.size())return;
    auto& st=l->curveStyles[ci];
    st.gx1=cxN+(st.gx1-cxN)*factor;st.gy1=cyN+(st.gy1-cyN)*factor;
    st.gx2=cxN+(st.gx2-cxN)*factor;st.gy2=cyN+(st.gy2-cyN)*factor;
}

// (#2820/#14000风主令) 悬停线框在图层内上移/下移一层遮盖次序 — 与相邻曲线交换
// 全部并行数组(锚点/矩形/反相/非闭合/样式), overlay与蒙版随重建同步
// (#2820/#14015-3) 循环切换: 已在最上→移到最底 / 已在最底→移到最顶
bool editorMoveHoveredCurveZ(bool forward){
    auto&ctx=editorCtx();
    if(!g_overlay.visible||g_overlay.hoverCurveIdx<0||g_overlay.isDrawing)return false;
    if(ctx.previewMode)return false;
    int li=-1,ci=-1;
    if(!hoveredCurveTarget(g_overlay.hoverCurveIdx,li,ci))return false;
    if(li<0||li>=(int)ctx.layers.size())return false;
    Layer* l=ctx.layers[li].get();
    if(!l||!l->isCurveLayer||l->isTextMask||l->locked)return false;
    alignCurveMeta(*l);
    const int n=(int)l->curveAnchors.size();
    if(n<2)return false;   // 单条曲线: 无层级可调
    const int gOld=g_overlay.hoverCurveIdx;   // 重建前的全局overlay索引
    int to=forward?(ci+1)%n:(ci-1+n)%n;       // 循环: 顶→底/底→顶
    if(to==ci)return false;
    auto swapAt=[&](auto&v){ if(ci<(int)v.size()&&to<(int)v.size())std::swap(v[ci],v[to]); };
    swapAt(l->curveAnchors);swapAt(l->curveIsRect);swapAt(l->curveInverted);
    swapAt(l->curveOpen);swapAt(l->curveStyles);
    syncOverlayFromCurveLayers();   // 层=权威: overlay/eraseMask/选区重建
    // 悬停跟随移动后的曲线: 层起始不变 → 新全局索引 = 旧全局 - 层内旧位置 + 层内新位置
    g_overlay.hoverCurveIdx=std::clamp(gOld-ci+to,0,
                                       (int)g_overlay.currentCurves().size()-1);
    ctx.markDirty();pushHistorySnapshot();g_viewer.needsUpdate=true;
    g_viewer.showToast(forward?_("线框上移一层"):_("线框下移一层"));
    return true;
}

// (#14708风主令) Ctrl+滚轮=改悬停矢量控制点压力(喷枪压力=浓度当量可>1);
// Ctrl+Shift=微调步进0.001; **重叠控制点全部改**(距悬停锚点≤1.5画布px, 含
// 收尾合并生成的端点[main,side]/内部峰[sideL,main,sideR]同位结构)。
// 0.8s突发窗口并入同一条历史(首格快照预编辑态); pressure参与vectorSig→RT重渲。
bool editorAdjustHoverAnchorPressure(float dirv,float step){
    auto&ctx=editorCtx();
    if(!g_overlay.visible||g_overlay.hoverCurveIdx<0||g_overlay.isDrawing)return false;
    if(g_overlay.isDraggingCurve||g_overlay.isDraggingPoint)return false;
    int li=-1,ci=-1;
    if(!hoveredCurveTarget(g_overlay.hoverCurveIdx,li,ci))return false;
    if(li<0||li>=(int)ctx.layers.size())return false;
    Layer* l=ctx.layers[li].get();
    if(!l||!l->isCurveLayer||l->locked)return false;
    if(ci<0||ci>=(int)l->curveAnchors.size())return false;
    auto&pts=l->curveAnchors[ci];
    int ai=g_overlay.hoverAnchorIdx;
    if(ai<0||ai>=(int)pts.size())return false;
    // (#14713) 非喷枪压力=压感域[0,1]; 喷枪=浓度当量[0.001,256]
    int shape=2;
    if(ci<(int)l->curveStyles.size())shape=l->curveStyles[ci].shape;
    const bool spray=(shape==2);
    float cw=(float)ctx.canvasW,ch=(float)ctx.canvasH;
    static double s_lastT=-1e9;
    double nowT=platformGetTime();
    if(nowT-s_lastT>0.8){ pushHistorySnapshot(); s_lastT=nowT; }
    float np=std::clamp(pts[ai].pressure+dirv*step,spray?0.001f:0.f,spray?256.f:1.f);
    const float thr=1.5f;   // 重叠判定半径(画布px)
    for(auto&p:pts){
        float dx=(p.x-pts[ai].x)*cw,dy=(p.y-pts[ai].y)*ch;
        if(dx*dx+dy*dy<=thr*thr)p.pressure=np;
    }
    ctx.markDirty();g_viewer.needsUpdate=true;
    return true;
}

// (#2820/#14015-4) 点在多边形内(射线法); poly=画布像素多边形(闭合填充区域)
static bool vecPointInPoly(const ImVec2& p,const std::vector<ImVec2>& poly){
    bool inside=false;
    const size_t n=poly.size();
    for(size_t i=0,j=n-1;i<n;j=i++){
        const ImVec2& a=poly[i];
        const ImVec2& b=poly[j];
        if((a.y>p.y)!=(b.y>p.y)&&
           p.x<(b.x-a.x)*(p.y-a.y)/(b.y-a.y)+a.x)inside=!inside;
    }
    return inside;
}
// (#2820/#14015-4) 点到线段距离
static float vecPointSegDist(const ImVec2& p,const ImVec2& a,const ImVec2& b){
    float abx=b.x-a.x,aby=b.y-a.y;
    float ab2=abx*abx+aby*aby;
    float t=ab2>1e-12f?std::clamp(((p.x-a.x)*abx+(p.y-a.y)*aby)/ab2,0.f,1.f):0.f;
    float cx=a.x+t*abx-p.x, cy=a.y+t*aby-p.y;
    return std::sqrt(cx*cx+cy*cy);
}

// (#2820/#13997) 矢量渐变填充应用: 画布拖动两点=渐变控制点,
// 起点色=前景/终止色=背景(各带alpha)。仅作用于选中的矢量线框图层;
// (#2820/#14015-4终版) 填充对象选择规则: 连线离散采样, 每个线框算重叠比例=
// 落入该线框区域(闭合=填充多边形内/贴边≤band; 非闭合=贴近轨迹≤描边半宽+band)
// 且未被上层遮盖的连线采样点÷连线采样总数, 取比例最高; 全部为0(连线在所有
// 线框外)不填充。遮盖(上层优先): 图层索引更大(栈序上层)或同层内曲线序更大的
// 矢量线框 — 闭合=填充多边形包含; 非闭合=描边环带(采样折线距离≤描边半宽)。
static void applyVectorGradientFill(EditorContext& ctx,float x0,float y0,float x1,float y1){
    std::vector<Layer*> tgt;
    for(int idx:ctx.getSelectedIndices()){
        if(idx<0||idx>=(int)ctx.layers.size())continue;
        Layer* cl=ctx.layers[idx].get();
        if(cl&&cl->isCurveLayer&&cl->isVectorLayer)tgt.push_back(cl);
    }
    if(tgt.empty()){
        g_viewer.showToast(_("请先在矢量图模式勾选“开启矢量图”"));
        return;
    }
    const float dx=x1-x0, dy=y1-y0;
    const float len2=dx*dx+dy*dy;
    const float len=std::sqrt(len2);
    if(len<2.f){ g_viewer.showToast(_("渐变控制点距离过近")); return; }
    const float band=std::max(4.f,len*0.05f);   // 重叠判定带宽(像素)

    // 全部矢量线框(遮盖源不限选中层 — 视觉上任何上层矢量框都遮盖)
    struct VecCand{
        Layer* l; int li,ci; bool open;
        std::vector<ImVec2> smp;   // 画布像素采样
        float hw;                  // 描边半宽(开放曲线遮盖判定)
    };
    std::vector<VecCand> all;
    for(int li=0;li<(int)ctx.layers.size();li++){
        Layer* cl=ctx.layers[li].get();
        if(!cl||!cl->isCurveLayer||!cl->isVectorLayer)continue;
        alignCurveMeta(*cl);
        for(int ci=0;ci<(int)cl->curveAnchors.size();ci++){
            if(!layerCurveValid(cl,ci))continue;
            VecCand c{}; c.l=cl;c.li=li;c.ci=ci;
            c.open=(ci<(int)cl->curveOpen.size())&&(cl->curveOpen[ci]!=0);
            bool rect=(ci<(int)cl->curveIsRect.size())&&cl->curveIsRect[ci];
            std::vector<ImVec2> norm;
            for(const auto& p:cl->curveAnchors[ci])norm.push_back({p.x,p.y});
            c.smp=c.open?sampleOpenCurve(norm,8,rect):sampleClosedCurve(norm,8,rect);
            for(auto&s:c.smp)s={s.x*(float)ctx.canvasW,s.y*(float)ctx.canvasH};
            // 边线半宽(#2830与editor_vector渲染同口径: 画笔大小=画布像素直径);
            // curveStyles已由alignCurveMeta对齐, 直接索引
            c.hw=0.5f*std::max(cl->curveStyles[ci].size,0.f);
            all.push_back(std::move(c));
        }
    }
    // 采样点是否被"上层"矢量线框遮盖(闭合=多边形包含; 开放=描边距离)
    auto covered=[&](const VecCand& self,const ImVec2& p)->bool{
        for(const auto& o:all){
            if(o.li<self.li||(o.li==self.li&&o.ci<=self.ci))continue;   // 仅上层
            if(!o.open){
                if(o.smp.size()>=3&&vecPointInPoly(p,o.smp))return true;
            }else if(o.hw>0.f){
                for(size_t k=0;k+1<o.smp.size();k++)
                    if(vecPointSegDist(p,o.smp[k],o.smp[k+1])<=o.hw+1.f)return true;
            }
        }
        return false;
    };

    // (#14015-4终版) 连线离散采样(M点): 重叠判定统一在连线域 —
    // 每个线框的重叠比例 = 未被上层遮盖的命中连线采样点 ÷ M
    const int M=64;
    std::vector<ImVec2> linePts((size_t)M);
    for(int k=0;k<M;k++){
        float t=(float)k/(float)(M-1);
        linePts[(size_t)k]={x0+t*dx,y0+t*dy};
    }
    // 点到线框轮廓折线的最近距离≤r
    auto nearOutline=[&](const ImVec2& p,const VecCand& c,float r)->bool{
        const auto& s=c.smp;
        const size_t n=s.size();
        if(n<2)return false;
        for(size_t i=0;i<n;i++){
            if(c.open){ if(i+1<n&&vecPointSegDist(p,s[i],s[i+1])<=r)return true; }
            else{ if(vecPointSegDist(p,s[i],s[(i+1)%n])<=r)return true; }
        }
        return false;
    };
    int bestLi=-1,bestCi=-1; float bestRatio=0.f;
    for(const auto& c:all){
        if(std::find(tgt.begin(),tgt.end(),c.l)==tgt.end())continue;   // 仅选中层为填充目标
        int hits=0;
        for(const auto& p:linePts){
            bool overlap;
            if(c.open){
                // 非闭合曲线: 连线贴近其轨迹(描边带+band)
                overlap=nearOutline(p,c,c.hw+band);
            }else{
                // 闭合线框: 连线点在填充区域内或贴近边界
                overlap=(c.smp.size()>=3&&vecPointInPoly(p,c.smp))||nearOutline(p,c,band);
            }
            if(overlap&&!covered(c,p))hits++;   // 被上层遮盖的连线部分不计
        }
        float ratio=(float)hits/(float)M;
        if(ratio>bestRatio){bestRatio=ratio;bestLi=c.li;bestCi=c.ci;}
    }
    // (#14015-4终版) 连线未与任何线框重叠(全在框外) → 不填充
    if(bestLi<0||bestCi<0){ g_viewer.showToast(_("渐变连线未与线框重叠")); return; }
    Layer* bestL=ctx.layers[bestLi].get();
    if(!bestL||bestCi>=(int)bestL->curveStyles.size()){ g_viewer.showToast(_("没有可填充的线框")); return; }
    Layer::VectorStyle& st=bestL->curveStyles[(size_t)bestCi];
    st.gradFill=true;
    memcpy(st.gc1,ctx.brush.color,4);      // 起始色=前景色
    memcpy(st.gc2,ctx.gradient.c2,4);      // 终止色=背景色
    st.gx1=x0/(float)ctx.canvasW; st.gy1=y0/(float)ctx.canvasH;
    st.gx2=x1/(float)ctx.canvasW; st.gy2=y1/(float)ctx.canvasH;
    st.gradMode=std::clamp(ctx.gradient.type,0,2);   // (#2858) 矢量渐变3种模式(线性/径向/角度)生效
    ctx.markDirty();g_viewer.needsUpdate=true;pushHistorySnapshot();
    g_viewer.showToast(_("已渐变填充线框"));
}

// (#2820/#14009-1) overlay曲线(展开序) → 矢量图线框图层判定(隐藏原线框折线用)
bool editorCurveOverlayIsVector(int overlayCurveIdx){
    int li=-1,ci=-1;
    if(!hoveredCurveTarget(overlayCurveIdx,li,ci))return false;
    auto&ctx=editorCtx();
    if(li<0||li>=(int)ctx.layers.size())return false;
    Layer*l=ctx.layers[li].get();
    return l&&l->isCurveLayer&&l->isVectorLayer;
}

// (#2820/#14009-6) Tab/Shift+Tab归编辑器判定(悬停控制点=调整层内遮盖次序):
// WndProc在ImGui事件入队前调用 — 返回true则该Tab不入ImGui队列(防切换面板焦点)
bool editorWantsTabKey(){
    auto&ctx=editorCtx();
    if(!isEditorActive()||ctx.previewMode)return false;
    if(!g_overlay.visible||g_overlay.isDrawing)return false;
    if(g_overlay.hoverCurveIdx<0||g_overlay.hoverAnchorIdx<0)return false;
    int li=-1,ci=-1;
    if(!hoveredCurveTarget(g_overlay.hoverCurveIdx,li,ci))return false;
    if(li<0||li>=(int)ctx.layers.size())return false;
    Layer*l=ctx.layers[li].get();
    if(!l||!l->isCurveLayer||l->isTextMask||l->locked)return false;  // 不可编辑=无层级可调
    // (#14095风主令) 悬停锚点时层级切换**永远有效**: 不再因弹出菜单/文本输入
    // 焦点放行Tab给ImGui(编辑器模式Tab已由editorTabBlockImGui全拦不入ImGui,
    // 焦点切换功能已移除, 无冲突面)
    return true;
}

// (#14093风主令) 编辑器模式Tab完全不入ImGui — 彻底去除面板输入焦点切换
// (工具面板/图层面板), 避免与悬停控制点Tab调整遮盖层级(editorWantsTabKey)
// 冲突。previewMode/编辑器外不拦(看图模式Tab导航不受影响)。
// 悬停控制点的层级调整走fcc keybind队列(inputOnKeyMessage已入队, 不受拦截影响)
bool editorTabBlockImGui(){
    if(!isEditorActive())return false;
    return !editorCtx().previewMode;
}

// (#2820/#14009-3) Shift+左键矢量渐变填充拖拽状态(两点=渐变控制点,画布坐标)
static struct { bool active=false; float sx=0.f,sy=0.f; } s_vecGrad;

bool editorVectorGradientPress(float mx,float my){
    auto&ctx=editorCtx();
    if(!isEditorActive())return false;
    // (#14072-5) 文档中存在矢量线框图层即可激活(旧实现要求已选中→
    // "经常失效"; 未选中时释放由applyVectorGradientFill给出操作提示)
    for(const auto&lp:ctx.layers){
        const Layer*cl=lp.get();
        if(cl&&cl->isCurveLayer&&cl->isVectorLayer&&!cl->curveAnchors.empty()){
            float cx,cy;ctx.screenToCanvas(mx,my,cx,cy);
            s_vecGrad.active=true;s_vecGrad.sx=cx;s_vecGrad.sy=cy;
            return true;
        }
    }
    return false;
}
bool editorVectorGradientDragActive(){return s_vecGrad.active;}
void editorVectorGradientRelease(){
    if(!s_vecGrad.active)return;
    s_vecGrad.active=false;
    auto&ctx=editorCtx();
    float ex,ey;ctx.screenToCanvas(ImGui::GetIO().MousePos.x,ImGui::GetIO().MousePos.y,ex,ey);
    applyVectorGradientFill(ctx,s_vecGrad.sx,s_vecGrad.sy,ex,ey);
}
void editorVectorGradientCancel(){s_vecGrad.active=false;}

// ============================================================================
// (#2830) 矢量图画笔 + 绑定线框
// ============================================================================

// (#14591/#2878统一链) 笔迹组(两模式共用): ≥2px采样组, 同位置合并压力累加
struct VecGrp { float x, y, p; };

// (#2830/#2878/#14591/#14597风主令) 矢量图画画笔笔迹收集状态(画布坐标):
// 绘画阶段矢量图渲染 — 组序列(≥2px采样, 同位置合并压力累加)=**实时渲染输入**
// (全程唯一数据, 只追加不修改)→editorRenderLiveGrp调
// renderVectorCurvesToRT直渲vectorTex(与收尾/编辑/看图同一条矢量渲染代码);
// 组只追加+CR样条局部性→已画完段渲染逐帧恒定(零变化#14597, 零闪烁);
// 收尾editorFinishVectorStroke按同一份采样执行控制点合并(#2896: 密集组→
// 稀疏贝塞尔锚点, 容差内形状/压力保真)。
// (#14519) pts压力: 压感笔笔压/喷枪定时叠加单元强度(鼠标/触摸=1)
static struct {
    bool active=false;
    Layer* layer=nullptr;   // 笔迹承载层(画完合并; 中断时孤儿清理)
    struct P { float x, y, p; };   // 画布坐标+压力(收尾闭合判定用)
    std::vector<P> pts;
    bool rmb=false;         // (#14072-2) 右键笔画: 收尾边线用背景色(不自动绑定)
    // (#2895/#14683风主令) 收尾闭合形态(起笔定): 0=自动判定(首尾相接, 左键/RPC)
    // 1=线框闭合(右键功能=线框: 按overlay线框口径终化为闭合曲线) 2=Alt非闭合曲线
    int closeMode=0;
    double startT=0.0;      // 起笔时刻(ImGui时间, 线框圆/椭圆识别的绘制时长)
    // (#2895/#14687风主令) Ctrl矩形线框: 起笔点/当前点(画布像素), 实时渲染
    // =该两点确定的矩形(大小随拖动改变)
    float rx0=0.f,ry0=0.f,rx1=0.f,ry1=0.f;
    // (#14519) 喷枪定时控制点: 静止时累积时间, 每1/30s在当前位置添重复
    // 控制点(=像素模式静止累积sprayRate=30同浓度增速)
    float idleT = 0.f;
    std::vector<VecGrp> grps;         // 组序列=实时渲染输入(收尾按此合并#2896)
    Layer::VectorStyle liveSt{};      // 实时渲染样式(起笔定)
} s_vecStroke;

// (#14591/#14597风主令) 笔迹组累积(两模式共用, 全程唯一数据): 新组追加
// (组序列前缀恒定+CR样条局部性→已画完段渲染逐帧恒定=零变化#14597);
// 同位置组压力累加(喷枪停留浓度实时渐浓, p=叠加次数, 停留等效=同位置
// N枚单位dab ADD累积=像素链语义, 见computeEdgeDabs停留等效)。
static void vecStrokeAddGrp(std::vector<VecGrp>& grps, float x, float y, float p){
    if(!grps.empty()&&grps.back().x==x&&grps.back().y==y){
        grps.back().p+=p;   // 同位置: 压力承载叠加次数(#14519/#14526)
        return;
    }
    grps.push_back({x,y,p});
}

// (#14591/#14597风主令) 绘画阶段矢量图渲染(**两模式同一条渲染链**): 渲染
// 输入=全部组(≥2px采样, 同位置合并)→renderVectorCurvesToRT直渲layer的
// vectorTex(与收尾/编辑/看图同一条矢量渲染代码)。组只追加+CR样条局部性
// (新增组只影响末段)→已画完段渲染逐帧恒定(零变化#14597零闪烁); 每组压力
// =渲染浓度(喷枪停留浓度实时渐浓); 单组=微偏移退化(点按/起笔停留, 样条
// centripetal重复点规避; dab半径≫偏移=同位置)。curveAnchors=本帧渲染输入
// (收尾editorFinishVectorStroke按同一份采样执行控制点合并#2896, 容差内保真)。
// (#2878统一链) clipTex/cmask=像素链选区/通道掩码(矢量链=INVALID/0xF)。
static void editorRenderLiveGrp(Layer* sl, const std::vector<VecGrp>& grps,
                                const Layer::VectorStyle& liveSt,
                                render::TexHandle clipTex, int cmask,
                                bool forceClosed=false){
    if(!sl||!sl->vectorTexHandle)return;
    auto&ctx=editorCtx();
    if(grps.empty())return;
    std::vector<Layer::CurvePt> render;
    render.reserve(grps.size()+1);
    for(const auto&g:grps)
        render.push_back({g.x/ctx.canvasW,g.y/ctx.canvasH,g.p});
    if(render.size()==1){
        auto a=render[0];
        render.push_back({a.x+0.25f/ctx.canvasW,
                          a.y+0.25f/ctx.canvasH,a.pressure});
    }
    if(render.size()<2)return;
    sl->curveAnchors={render};
    sl->curveIsRect={false};
    sl->curveInverted={false};
    // 实时形态=收尾形态(零跳变): 线框笔画(closeMode=1)锚点≥3即闭合渲染,
    // 画线框过程闭环跟随光标(同overlay闭合预览); 锚点不足退开弧(点按浓斑有效)
    sl->curveOpen={(forceClosed&&render.size()>=3)?0:1};
    sl->curveStyles={liveSt};
    VectorCurveData data;
    if(layerVectorData(*sl,data))
        renderVectorCurvesToRT(ctx.canvasW,ctx.canvasH,data,sl->vectorTexHandle,
                               1.f,0.f,0.f,0,0,true,clipTex,cmask);   // 快速压力回查(#14597防卡)
}
// (#2895/#14687风主令) Ctrl矩形线框实时渲染: 起笔点→当前点矩形(4角直角闭合,
// isRect), 大小随拖动改变; 与收尾同一输入=松手零跳变
static void editorRenderLiveRect(Layer* sl,float x0,float y0,float x1,float y1,
                                 const Layer::VectorStyle& liveSt){
    if(!sl||!sl->vectorTexHandle)return;
    auto&ctx=editorCtx();
    if(ctx.canvasW<=0||ctx.canvasH<=0)return;
    float cw=(float)ctx.canvasW,ch=(float)ctx.canvasH;
    if(x1<x0)std::swap(x0,x1);
    if(y1<y0)std::swap(y0,y1);
    std::vector<Layer::CurvePt> rect={{x0/cw,y0/ch,1.f},{x1/cw,y0/ch,1.f},
                                      {x1/cw,y1/ch,1.f},{x0/cw,y1/ch,1.f}};
    sl->curveAnchors={rect};
    sl->curveIsRect={true};
    sl->curveInverted={false};
    sl->curveOpen={0};
    sl->curveStyles={liveSt};
    VectorCurveData data;
    if(layerVectorData(*sl,data))
        renderVectorCurvesToRT(ctx.canvasW,ctx.canvasH,data,sl->vectorTexHandle,
                               1.f,0.f,0.f,0,0,true,render::INVALID_TEX,0xF);
}

// 矢量模式包装(s_vecStroke状态)
static void editorRenderLiveStroke(){
    if(s_vecStroke.closeMode==3){
        float dx=s_vecStroke.rx1-s_vecStroke.rx0,dy=s_vecStroke.ry1-s_vecStroke.ry0;
        if(std::abs(dx)>1.f||std::abs(dy)>1.f){
            editorRenderLiveRect(s_vecStroke.layer,s_vecStroke.rx0,s_vecStroke.ry0,
                                 s_vecStroke.rx1,s_vecStroke.ry1,s_vecStroke.liveSt);
            return;
        }   // 点按无拖动=退自由笔画实时渲染(浓斑可见)
    }
    editorRenderLiveGrp(s_vecStroke.layer,s_vecStroke.grps,s_vecStroke.liveSt,
                        render::INVALID_TEX,0xF,s_vecStroke.closeMode==1);
}

// (#14072-2) 最近一次overlay曲线由右键画出(input_handler按下处置位):
// 矢量图勾选时右键画的线框=当前画笔+背景色
bool editorCurveDrawnWithRmb=false;

// (#14072-2) 锚点LMB消费标志(input_handler置位, editor_ui读后即清)
static bool s_anchorLmbConsumed=false;
void editorNotifyAnchorLmbConsumed(){s_anchorLmbConsumed=true;}
static bool editorAnchorLmbConsumedRead(){bool v=s_anchorLmbConsumed;s_anchorLmbConsumed=false;return v;}

// (#14080) 标准形式图层名判定: 前缀+纯数字(如"矢量图3"/"线框01");
// 自动改名仅作用于标准名 — 手动改过名的图层绝不自动改名
// (#14083) 前缀经i18n翻译(层名以用户语言存储)
// (#2830) 导出供editor_rpc vector_set/vector_bind共用(同一改名语义)
bool isStdLayerName(const char* prefix,const std::string& name){
    const std::string base=layerNameStripPage(name);   // (#14960) "P<n> "页前缀不参与标准名判定
    const size_t kLen=strlen(prefix);
    if(base.size()<=kLen||base.compare(0,kLen,prefix,kLen)!=0)return false;
    for(size_t i=kLen;i<base.size();i++)
        if(base[i]<'0'||base[i]>'9')return false;
    return true;
}

// (#2830) 矢量图线框图层命名: "矢量图<id>"(id=现有最大+1);
// (#2924风主令) 矢量图/线框统一两位数字补零("矢量图01"/"线框01", 排序友好同风格)
// (#14083) 名字经i18n; (#2830) 导出供editor_rpc共用
std::string nextVectorLayerName(const EditorContext& ctx,bool toVector){
    const char* prefix=toVector?_("矢量图"):_("线框");
    const size_t kLen=strlen(prefix);
    int maxId=0;
    for(const auto&lp:ctx.layers){
        const Layer*l=lp.get();
        if(!l||!isStdLayerName(prefix,l->name))continue;
        // (#14960) 编号扫描剥离 "P<n> " 页前缀(页归属层名带前缀, 编号仍全局唯一)
        int id=atoi(layerNameStripPage(l->name).c_str()+kLen);
        if(id>maxId)maxId=id;
    }
    char buf[48];
    snprintf(buf,sizeof buf,"%s%02d",prefix,maxId+1);
    return std::string(buf);
}

// (#2830) 当前画笔参数→边线样式(结构同画笔参数)
static Layer::VectorStyle vectorStyleFromBrush(const EditorContext& ctx){
    Layer::VectorStyle st;
    st.size=ctx.brush.size;
    st.hardness=ctx.brush.hardness;
    st.opacity=ctx.brush.opacity;
    memcpy(st.color,ctx.brush.color,4);
    st.shape=(int)ctx.brush.shape;
    // (#14524) 压感调制由硬度驱动(渲染端paintEdgeDabs分桶同式):
    // prSz/prOp字段废弃保留(旧档序列化兼容, 渲染不读)
    return st;
}

// (#2830) 点击线框锚点: 切换该线框边线与当前画笔的绑定
// 绑定=边线参数实时跟随画笔参数(同步见editorSyncBrushBoundEdges);
// 用当前画笔参数覆盖边线参数, 非闭合曲线同时去除渐变填充
bool editorToggleBrushBoundEdge(int overlayCurveIdx){
    auto&ctx=editorCtx();
    if(!isEditorActive())return false;
    int li=-1,ci=-1;
    if(!hoveredCurveTarget(overlayCurveIdx,li,ci))return false;
    Layer*l=ctx.layers[li].get();
    if(!l||ci>=(int)l->curveStyles.size())return false;
    Layer::VectorStyle& st=l->curveStyles[ci];
    st.brushBound=!st.brushBound;
    if(st.brushBound){
        // (#14078-4) 绑定非矢量图线框: 自动把线框和所在图层转为矢量图线框图层
        if(!l->isVectorLayer){
            l->isVectorLayer=true;
            l->name=ctx.ensureUniqueName(layerPagePrefix(l->page)+
                nextVectorLayerName(ctx,true),li);   // (#14078-5) 改名"矢量图<id>"(#2944 保留页前缀)
        }
        Layer::VectorStyle bs=vectorStyleFromBrush(ctx);
        // 覆盖边线参数, 保留渐变填充字段(非闭合曲线去除渐变)
        st.size=bs.size;st.hardness=bs.hardness;st.opacity=bs.opacity;
        memcpy(st.color,bs.color,4);st.shape=bs.shape;
        if(ci<(int)l->curveOpen.size()&&l->curveOpen[ci]!=0)st.gradFill=false;
        g_viewer.showToast(_("已绑定边线到画笔"));
    }else{
        g_viewer.showToast(_("已取消边线绑定"));   // 保留参数
    }
    ctx.markDirty();g_viewer.needsUpdate=true;
    pushHistorySnapshot();   // (#14080-6) 矢量图操作纳入undo/redo
    return true;
}

// (#3006/#15281风主令 msg#15283改述) 画笔标签页激活时**点击**(左键按下→未移动→
// 抬起, 判定在input_handler抬起帧)矢量图线框/曲线控制点:
// 把该线框**边线参数**(结构同画笔#2830)设为当前画笔参数 — 与历史画笔
// "应用"同一口径(size/hardness/opacity/color/shape)。仅矢量图线框层生效
// (非矢量线框=蒙版语义, 边线参数无渲染含义); 纯工具参数变更(不动文档,
// 不置dirty/不入undo)。无变化返回false(不打扰拖拽同一按下沿的后续流程)
bool editorPickBrushFromEdge(int overlayCurveIdx){
    auto&ctx=editorCtx();
    if(!isEditorActive())return false;
    int li=-1,ci=-1;
    if(!hoveredCurveTarget(overlayCurveIdx,li,ci))return false;
    Layer*l=ctx.layers[li].get();
    if(!l||!l->isVectorLayer||ci>=(int)l->curveStyles.size())return false;
    const Layer::VectorStyle& st=l->curveStyles[ci];
    // 无边线(仅填充: size/硬度/透明度≈0, 与矢量渲染边线可见谓词同口径
    // editor_vector.cpp renderEdge)→无可拾取参数, 不破坏当前画笔
    if(st.size<=0.01f||st.hardness<=0.01f||st.opacity<=0.01f)return false;
    if(ctx.brush.size==st.size&&ctx.brush.hardness==st.hardness&&
       ctx.brush.opacity==st.opacity&&ctx.brush.shape==(BrushShape)st.shape&&
       !memcmp(ctx.brush.color,st.color,4))return false;
    ctx.brush.size=st.size;
    ctx.brush.hardness=st.hardness;
    ctx.brush.opacity=st.opacity;   // (#14072-8口径: 与col[3]各自承载)
    memcpy(ctx.brush.color,st.color,4);
    ctx.brush.shape=(BrushShape)st.shape;
    g_viewer.showToast(_("已取边线参数为画笔参数"));
    g_viewer.needsUpdate=true;
    return true;
}

// (#2830) 取消勾选"绑定": 取消所有绑定(保留参数)
static void editorCancelAllBrushBinds(){
    auto&ctx=editorCtx();
    bool any=false;
    for(auto&lp:ctx.layers){
        Layer*l=lp.get();
        if(!l||!l->isCurveLayer)continue;
        for(auto&st:l->curveStyles){
            if(st.brushBound){st.brushBound=false;any=true;}
        }
    }
    if(any)g_viewer.showToast(_("已取消所有绑定"));
}

// (#2830) 绑定期画笔参数实时同步到已绑定边线(每帧; 有变化才写)
// (#14080-6) 参数调节(滑条释放dragDone)置快照请求, 同步完成后统一入undo
static bool s_bindSnapPending=false;
static void editorSyncBrushBoundEdges(){
    auto&ctx=editorCtx();
    if(!isEditorActive())return;
    for(auto&lp:ctx.layers){
        Layer*l=lp.get();
        if(!l||!l->isCurveLayer)continue;
        for(auto&st:l->curveStyles){
            if(!st.brushBound)continue;
            if(st.size!=ctx.brush.size||st.hardness!=ctx.brush.hardness||
               st.opacity!=ctx.brush.opacity||st.shape!=(int)ctx.brush.shape||
               memcmp(st.color,ctx.brush.color,4)!=0){
                st.size=ctx.brush.size;st.hardness=ctx.brush.hardness;
                st.opacity=ctx.brush.opacity;st.shape=(int)ctx.brush.shape;
                memcpy(st.color,ctx.brush.color,4);
                ctx.markDirty();g_viewer.needsUpdate=true;
            }
        }
    }
    if(s_bindSnapPending){
        s_bindSnapPending=false;
        pushHistorySnapshot();   // 绑定参数调节入undo(同步完成后)
    }
}

// (#2895/#14683风主令) 矢量线框笔画收尾锚点: 与overlay画线框**同一条**成形口径
// (fitWireframeFromFreehand: 最小直径过滤→快速弧圆/椭圆识别→闭合拟合), 度量空间
// =屏幕像素(识别阈值/拟合容差随缩放与画线框一致), 锚点压力=最近原始笔迹点
// (#14519同式)=喷枪停留浓度/压感保留。out=归一化锚点, kind=成形类别;
// false=未成形(点按/低于最小直径)
// (#14731) air=喷枪: 压力回查在聚合序列上(精确同位置点压力累加=实时链组
// 叠加口径) — 旧口径平局取先入者p=1, 停留叠加浓度全丢; 非喷枪无浓度概念
// (#14703)保持原平局取先(域[0,1])
static bool wireframeStrokeAnchors(const std::vector<std::pair<float,float>>& pts,
                                   const std::vector<float>& pressures,
                                   double durationSec, bool air,
                                   std::vector<Layer::CurvePt>& out,int& kind){
    auto&ctx=editorCtx();auto&v=g_viewer;
    kind=WireframeFit::None;
    if(pts.size()<3||ctx.canvasW<=0||ctx.canvasH<=0)return false;
    float prec=std::clamp(ctx.curve.precision,0.1f,3.0f);
    int numAnchors=std::clamp((int)std::lround(16.0f/prec),4,24);
    int cap=std::max(24,(int)pts.size());
    int freehandAnchors=std::clamp((int)std::lround(16.0f/prec),4,std::min(cap,192));
    float cw=(float)ctx.canvasW,ch=(float)ctx.canvasH;
    // 画布像素→屏幕像素(与screenToCanvas互逆); 图像未就绪时按画布空间度量
    float dispW=(v.dimsLoaded?v.baseW*v.scale:cw), dispH=(v.dimsLoaded?v.baseH*v.scale:ch);
    float imgL=(v.dimsLoaded?v.screenW*0.5f+v.offsetX-dispW*0.5f:0.f);
    float imgT=(v.dimsLoaded?v.screenH*0.5f+v.offsetY-dispH*0.5f:0.f);
    float kx=dispW/cw, ky=dispH/ch;
    std::vector<ImVec2> scr,norm;
    scr.reserve(pts.size()); norm.reserve(pts.size());
    for(const auto&p:pts){
        scr.push_back({imgL+(float)p.first*kx,imgT+(float)p.second*ky});
        norm.push_back({(float)p.first/cw,(float)p.second/ch});
    }
    WireframeFit fit=fitWireframeFromFreehand(scr,norm,durationSec,numAnchors,
                                              freehandAnchors,dispW,dispH,prec,false,
                                              [&](const ImVec2&s){return ImVec2{(s.x-imgL)/dispW,(s.y-imgT)/dispH};});
    if(fit.kind==WireframeFit::None)return false;
    out.reserve(fit.anchors.size());
    // (#14731) air聚合: 同位置点压力累加(实时链组口径, 停留浓度不丢)
    std::vector<float> agx,agy,agp;
    if(air&&pressures.size()==pts.size()){
        agx.reserve(pts.size());agy.reserve(pts.size());agp.reserve(pts.size());
        for(size_t j=0;j<pts.size();j++){
            if(!agx.empty()&&agx.back()==(float)pts[j].first&&
               agy.back()==(float)pts[j].second)
                agp.back()+=pressures[j];
            else{agx.push_back((float)pts[j].first);
                 agy.push_back((float)pts[j].second);
                 agp.push_back(pressures[j]);}
        }
    }
    for(const auto&a:fit.anchors){
        float pr=1.f;
        if(!agx.empty()){
            float nx=a.x*cw,ny=a.y*ch,best=1e30f;
            for(size_t j=0;j<agx.size();j++){
                float ddx=agx[j]-nx,ddy=agy[j]-ny;
                float d2=ddx*ddx+ddy*ddy;
                if(d2<best){best=d2;pr=agp[j];}
            }
        }else if(pressures.size()==pts.size()){
            float nx=a.x*cw,ny=a.y*ch,best=1e30f;
            for(size_t j=0;j<pts.size();j++){
                float ddx=(float)pts[j].first-nx,ddy=(float)pts[j].second-ny;
                float d2=ddx*ddx+ddy*ddy;
                if(d2<best){best=d2;pr=pressures[j];}
            }
        }
        out.push_back({a.x,a.y,pr});
    }
    kind=fit.kind;
    return true;
}

// (#14731) 线框终化喷枪浓度守恒: wireframeStrokeAnchors成形结果覆盖通用合并
// 输出=⑤沉积守恒链(baseN/cell)被绕过→浓度大幅丢失根因: 基线(实时链)每采样
// 段≥1 dab(慢画/密集采样浓度≫1/spacingBase), 成形锚点压力=最近原始点压力
// (普通全1)→渲染浓度=1/spacingBase→丢失量∝笔宽(粗喷枪最重)。补偿与⑤
// (#14710)同口径: 每锚格=归属其的原始弧(几何最近锚归属=渲染端sampleCurve
// WithPress喷枪最近锚点浓度归属同式), baseN=格内基线dab估计(dabEst含每弧
// 8枚下限), cell=渲染端锚间连线半格/spacing(纯比例), dens=baseN/cell→渲染
// 端间距=spacingBase/dens展开同量dab; 停留叠加浓度(回查聚合压力)与dens取
// max。成形几何≠笔迹几何(圆/椭圆重构): 基线浓度按最近锚归属摊到成形环上
// (闭合缺口段=成形语义浓度, 分布均匀化在锚粒度)。
static void vecStrokeDensifyWireframe(std::vector<Layer::CurvePt>& wf,
                                      const std::vector<std::pair<float,float>>& pts,
                                      const Layer::VectorStyle& st){
    if(st.shape!=2||wf.size()<3||pts.size()<3)return;
    auto&ctx=editorCtx();
    const float cw=(float)ctx.canvasW,ch=(float)ctx.canvasH;
    if(cw<=0||ch<=0)return;
    // g序列(同①几何口径): 精确同位置合并(浓度归属只需几何, 压力已在回查聚合)
    std::vector<float> gx,gy;
    gx.reserve(pts.size());gy.reserve(pts.size());
    for(size_t i=0;i<pts.size();i++){
        if(!gx.empty()&&gx.back()==(float)pts[i].first&&
           gy.back()==(float)pts[i].second)continue;
        gx.push_back((float)pts[i].first);gy.push_back((float)pts[i].second);
    }
    const int n=(int)gx.size();
    if(n<3)return;
    const float spacing=std::max(1.f,st.size*0.5f*0.25f);   // 同渲染端spacingBase
    auto dabEst=[&](float len){return std::max(8.f,len/spacing+1.f);};
    const size_t M=wf.size();
    std::vector<float> wx(M),wy(M);
    for(size_t m=0;m<M;m++){wx[m]=wf[m].x*cw;wy[m]=wf[m].y*ch;}
    // 每g点归属几何最近wf锚 → 弧归属末端g点所属锚(开放基线无环绕弧)
    std::vector<int> own(n);
    for(int i=0;i<n;i++){
        float best=1e30f;int bi=0;
        for(size_t m=0;m<M;m++){
            float dx=gx[i]-wx[m],dy=gy[i]-wy[m];
            float d2=dx*dx+dy*dy;
            if(d2<best){best=d2;bi=(int)m;}
        }
        own[i]=bi;
    }
    std::vector<float> baseN(M,0.f);
    for(int s=0;s+1<n;s++)
        baseN[own[s+1]]+=dabEst(std::hypot(gx[s+1]-gx[s],gy[s+1]-gy[s]));
    // cell=渲染端锚间连线半格/spacing(wf闭合环形首尾互邻; 渲染段=锚点连线
    // +闭合段补描, 段dab=段长×dens/spacingBase=纯比例口径#14710)
    for(size_t m=0;m<M;m++){
        size_t pm=(m+M-1)%M,nx2=(m+1)%M;
        float cell=0.5f*(std::hypot(wx[m]-wx[pm],wy[m]-wy[pm])
                        +std::hypot(wx[m]-wx[nx2],wy[m]-wy[nx2]))/spacing;
        float dens=baseN[m]/std::max(cell,0.05f);
        wf[m].pressure=std::max(wf[m].pressure,std::min(dens,256.f));
    }
}

// ============================================================================
// (#2896风主令#14692~#14702) 矢量图笔迹收尾**通用控制点合并链** — 所有画笔共用
// (像素模式不合并#14694: 收尾烧录像素层, pxGrps须与实时渲染逐位一致)
// 密集采样组(一条笔画数百~数千组)→稀疏贝塞尔控制点, 六步:
// ① 组构建=与实时链vecStrokeAddGrp逐位一致的精确同位置累加(压力=叠加次数): g即
//    实时渲染真基线, 任何粗化都会让⑤低估基线dab数→合并后淡(#14701根修);
// ② 峰单元(喷枪): 精确停留组+抖动簇(手抖往返), N按渲染端承载采样数折算;
// ③ 重叠控制点结构(#14698老语义): 起点[main在首,sideR]/终点[sideL,main在尾]=每端点
//    重叠2控制点(曲线首/末采样重合main→初始dab与终点补dab取N, #14702根修), 内部峰
//    [sideL,main,sideR]=3点; side沿来路/去向偏kOff破最近锚点平局+承载两侧连线浓度;
//    单元间普通组→fitFreehandCurveAnchors开放RDP稀疏化(贝塞尔特性根修#14692);
// ④ 压力保真补点: 段内插值偏差>kPressEps才补(渲染computeEdgeDabs #14524同式);
// ⑤ 沉积守恒: p=max(p,基线格dab数/合并格dab数)→渲染端rep=round(p)展开同量单位dab;
// ⑥ <1显示px去重(语义点豁免)+闭合首尾重合去尾。
// out=归一化锚点(与实时渲染同一坐标口径), pressure=该锚点压力/叠加次数/密度。
static void vecStrokeMergeAnchors(const std::vector<std::pair<float,float>>& pts,
                                  const std::vector<float>& pressures,
                                  const Layer::VectorStyle& st, bool closed,
                                  std::vector<Layer::CurvePt>& out){
    auto&ctx=editorCtx();auto&v=g_viewer;
    out.clear();
    if(ctx.canvasW<=0||ctx.canvasH<=0)return;
    const float cw=(float)ctx.canvasW,ch=(float)ctx.canvasH;
    const float scale=v.scale>0.01f?v.scale:1.f;
    struct G{float x,y,p;};
    // ① 组构建(与实时链vecStrokeAddGrp逐位一致): 仅精确同位置连续点合并, 压力累加=
    //    停留叠加次数。慢画/抖动时实时链每idle tick生成独立密集组(每弧渲染端≥1枚
    //    dab), 亚阈值合并会粗化真基线→⑤按粗化g低估基线dab数→合并后必淡(#14701根修)
    std::vector<G> g;g.reserve(pts.size());
    for(size_t i=0;i<pts.size();i++){
        float p=(i<pressures.size())?pressures[i]:1.f;
        if(!g.empty()&&g.back().x==(float)pts[i].first&&g.back().y==(float)pts[i].second)
            g.back().p+=p;   // 压力承载叠加次数(#14526)
        else g.push_back({(float)pts[i].first,(float)pts[i].second,p});
    }
    if(g.empty())g.push_back({cw*0.5f,ch*0.5f,1.f});   // RPC空笔迹兜底(原口径)
    if(g.size()==1){   // 点按: 2锚点微偏移0.25px(样条centripetal重复点退化规避)
        out.push_back({g[0].x/cw,g[0].y/ch,g[0].p});
        out.push_back({(g[0].x+0.25f)/cw,(g[0].y+0.25f)/ch,g[0].p});
        return;
    }
    const int n=(int)g.size();
    const float prec=std::clamp(ctx.curve.precision,0.1f,3.0f);
    // 度量域=屏幕像素(与wireframeStrokeAnchors/画线框同口径); 图像未就绪退画布空间
    const float dispW=(v.dimsLoaded?v.baseW*scale:cw),
                dispH=(v.dimsLoaded?v.baseH*scale:ch);
    const float kx=dispW/cw,ky=dispH/ch;   // 画布px→显示px(去重阈值)
    // 喷枪dab间距(渲染端strokeComputeDabsImpl: max(1,r*0.25))与采样段数(8段/弧) —
    // 沉积守恒判据需用"渲染端将产生的dab枚数"度量
    const float spacing=std::max(1.f,st.size*0.5f*0.25f);
    auto dabEst=[&](float len){ return std::max(8.f,len/spacing+1.f); };
    const float kOff=0.5f;   // side点沿路径微偏移(画布px; ≪笔宽与拟合容差=形状无损)
    // ② 峰单元识别(喷枪叠加语义): 精确停留组(p>1.0001)+抖动簇(锚定吸收距簇首<3×采样阈
    //    的连续同压组; 组数>=3且路径长>3×跨度=手抖往返而非单向推进, 慢画不成簇)。
    //    N=簇内弧基线dab数/承载采样数(main渲染端承载=起点初始dab+近侧满rep采样, 仿真
    //    merge_sim4标定: 起点5/终点4/内部8); 质心位置形状无损(±跨度≪拟合容差)。
    //    首尾组恒成单元(#14702起始点几乎不会生成2个叠加控制点→必然丢失浓度), 已被峰
    //    簇覆盖(rep==0或end==n-1)不重复; 非喷枪无叠加语义→单元仅首尾(单锚发射)。
    struct Peak{int rep,end;float x,y,N;};
    std::vector<Peak> units;
    const bool air=(st.shape==2);
    if(air){
        const float clR=6.f/scale,clR2=clR*clR;
        for(int i=0;i<n;){
            if(g[i].p>1.0001f){units.push_back({i,i,g[i].x,g[i].y,g[i].p});i++;continue;}
            int j=i+1;
            while(j<n){
                float dx=g[j].x-g[i].x,dy=g[j].y-g[i].y;
                if(dx*dx+dy*dy>=clR2||g[j].p>1.0001f)break;
                j++;
            }
            j--;
            int cnt=j-i+1;
            if(cnt>=3){
                float cx=0.f,cy=0.f,path=0.f,arcsum=0.f;
                for(int s=i;s<=j;s++){cx+=g[s].x;cy+=g[s].y;}
                cx/=(float)cnt;cy/=(float)cnt;
                float span=std::hypot(g[j].x-g[i].x,g[j].y-g[i].y);
                for(int s=i;s<j;s++){
                    float d=std::hypot(g[s+1].x-g[s].x,g[s+1].y-g[s].y);
                    path+=d;arcsum+=dabEst(d);
                }
                if(path>3.f*span){
                    float denom=(i==0)?5.f:(j==n-1)?4.f:8.f;
                    units.push_back({i,j,cx,cy,std::max(arcsum/denom,g[i].p)});
                    i=j+1;continue;
                }
            }
            i++;
        }
    }
    bool cov0=false,covN=false;
    for(const Peak&u:units){if(u.rep==0)cov0=true;if(u.end==n-1)covN=true;}
    if(!cov0)units.insert(units.begin(),{0,0,g[0].x,g[0].y,g[0].p});
    if(!covN)units.push_back({n-1,n-1,g[n-1].x,g[n-1].y,g[n-1].p});
    // ③ 锚点发射+段拟合。重叠结构(ca4c649b6老语义, #14698"每端点重叠2个控制点/每个
    //    点最多3个"): 起点=[main在首,sideR]→曲线首采样重合main=初始dab压力N; 终点=
    //    [sideL,main在尾]→末采样重合main=终点补描dab压力N; 内部峰=[sideL,main,sideR]
    //    =基线"峰组±邻弧各4采样取N"逐位对应。side点沿来路/去向偏kOff: 破最近锚点同位
    //    平局(平局取先入者)且承载两侧连线浓度。单元间普通组→开放RDP段拟合(贝塞尔稀疏
    //    化, 峰吸收簇内组不参与)。ancPos=④⑤格位置(sideL=rep/sideR=end/普通=idx/main
    //    无格), ancEnd=簇尾(吸收弧区间[rep,end)), ancDup=同位语义点豁免去重
    enum{K_MAIN=0,K_SL=1,K_SR=2,K_NORM=3};
    std::vector<Layer::CurvePt> anc;
    std::vector<int> ancPos,ancEnd;
    std::vector<char> ancKind,ancDup;
    auto pushAnc=[&](float nx,float ny,float p,int pos,int end,char kind,char dup){
        anc.push_back({nx,ny,p});ancPos.push_back(pos);ancEnd.push_back(end);
        ancKind.push_back(kind);ancDup.push_back(dup);
    };
    for(size_t ui=0;ui<units.size();ui++){
        const Peak&u=units[ui];
        int r=u.rep,e=u.end;float x=u.x,y=u.y;
        bool first=ui==0,last=ui+1==units.size();
        float fx,fy,bx,by;   // 去向/来路单位向量(画布px)
        if(e+1<n){fx=g[e+1].x-x;fy=g[e+1].y-y;}
        else if(r>0){fx=x-g[r-1].x;fy=y-g[r-1].y;}
        else{fx=1.f;fy=0.f;}
        if(r>0){bx=g[r-1].x-x;by=g[r-1].y-y;}
        else if(e+1<n){bx=x-g[e+1].x;by=y-g[e+1].y;}
        else{bx=-1.f;by=0.f;}
        float lf=std::hypot(fx,fy);if(lf<1e-6f){fx=1.f;fy=0.f;}else{fx/=lf;fy/=lf;}
        float lb=std::hypot(bx,by);if(lb<1e-6f){bx=-1.f;by=0.f;}else{bx/=lb;by/=lb;}
        if(!air){
            pushAnc(x/cw,y/ch,u.N,r,r,K_NORM,0);
        }else if(first){
            pushAnc(x/cw,y/ch,u.N,-1,e,K_MAIN,1);
            pushAnc((x+fx*kOff)/cw,(y+fy*kOff)/ch,1.f,e,e,K_SR,1);
        }else if(last){
            pushAnc((x+bx*kOff)/cw,(y+by*kOff)/ch,1.f,r,r,K_SL,1);
            pushAnc(x/cw,y/ch,u.N,-1,e,K_MAIN,1);
        }else{
            pushAnc((x+bx*kOff)/cw,(y+by*kOff)/ch,1.f,r,r,K_SL,1);
            pushAnc(x/cw,y/ch,u.N,-1,e,K_MAIN,1);
            pushAnc((x+fx*kOff)/cw,(y+fy*kOff)/ch,1.f,e,e,K_SR,1);
        }
        if(ui+1<units.size()){
            int s0=e+1,s1=units[ui+1].rep-1;
            if(s1>=s0){
                std::vector<ImVec2> seg;seg.reserve((size_t)(s1-s0+3));
                seg.push_back({x/cw,y/ch});
                for(int s=s0;s<=s1;s++)seg.push_back({g[s].x/cw,g[s].y/ch});
                seg.push_back({units[ui+1].x/cw,units[ui+1].y/ch});
                std::vector<ImVec2> fitted=fitFreehandCurveAnchors(
                    seg,(int)seg.size(),dispW,dispH,prec,true);
                for(size_t f=1;f+1<fitted.size();f++){
                    int bi=s0;float best=1e30f;
                    for(int s=s0;s<=s1;s++){
                        float dx=g[s].x/cw-fitted[f].x,dy=g[s].y/ch-fitted[f].y;
                        float d2=dx*dx+dy*dy;
                        if(d2<best){best=d2;bi=s;}
                    }
                    pushAnc(fitted[f].x,fitted[f].y,g[bi].p,bi,bi,K_NORM,0);
                }
            }
        }
    }
    // 峰吸收弧区间(④⑤共用): 簇内弧基线沉积由main的N承载, 不得重复计入连线密度或补点
    auto inPeakArc=[&](int s){
        for(const Peak&u:units)if(u.rep<=s&&s<u.end)return true;
        return false;
    };
    // ④ 压力保真补点(每轮补区间内最大偏差点; 预算32; main邻接区间=浓度台阶不插值)
    const float kPressEps=0.05f;
    for(int budget=32;budget>0;budget--){
        float worst=kPressEps;int insAt=-1,insIdx=-1;
        for(size_t m=0;m+1<anc.size();m++){
            if(ancKind[m]==K_MAIN||ancKind[m+1]==K_MAIN)continue;
            int u=ancPos[m],w=ancPos[m+1];
            if(w<=u+1)continue;
            float pu=anc[m].pressure,pw=anc[m+1].pressure;
            for(int s=u+1;s<w;s++){
                if(inPeakArc(s))continue;
                float t=(float)(s-u)/(float)(w-u);
                float ev=std::abs(g[s].p-(pu+(pw-pu)*t));
                if(ev>worst){worst=ev;insAt=(int)m+1;insIdx=s;}
            }
        }
        if(insIdx<0)break;
        anc.insert(anc.begin()+insAt,{g[insIdx].x/cw,g[insIdx].y/ch,g[insIdx].p});
        ancPos.insert(ancPos.begin()+insAt,insIdx);ancEnd.insert(ancEnd.begin()+insAt,insIdx);
        ancKind.insert(ancKind.begin()+insAt,(char)K_NORM);ancDup.insert(ancDup.begin()+insAt,0);
    }
    // ④b (#14710) 喷枪密度保真补点: 不均匀直线浓度载体=组间距(基线dab密度沿程
    //    变化, 锚点压力全1) → ④压力插值判据不可见 → ③RDP共线折叠成大格 → ⑤格
    //    内基线dab数被平均成单一p = 渐变浓度均匀化+浓区丢浓度。**累积dab等分
    //    打包**: 不均匀区间(弧密度max/min>1.5)内补点=基线累积dab等值点 → 每格
    //    渲染dab数=等步长Δ=基线该格dab数 → 浓区格小/淡区格疏, 分布按基线密度
    //    保留; 均匀区间不补(大格⑤平均=均匀密度, sim6场景D/E 4锚点)。贪心"最偏
    //    弧"版本已废弃(均匀细分→台阶仍被格平均抹平, sim6场景B浓区0.628实证)。
    //    ancDup=1豁免⑥去重(密集组<1显示px不被删, 密度信息优先#14699); 总预算24。
    if(air){
        const float kUniRatio=1.5f;
        struct Rng{int m,u,w;float dsum;};
        std::vector<Rng> rngs;float totAll=0.f;
        for(size_t m=0;m+1<anc.size();m++){
            if(ancKind[m]==K_MAIN||ancKind[m+1]==K_MAIN)continue;
            int u=ancPos[m],w=ancPos[m+1];
            if(w<=u+1)continue;
            float dMin=1e30f,dMax=0.f,dsum=0.f;
            for(int s=u;s<w;s++){
                if(inPeakArc(s))continue;
                float d=std::hypot(g[s+1].x-g[s].x,g[s+1].y-g[s].y);
                float ds=dabEst(d);dsum+=ds;
                if(d>1e-4f){float den=ds/d;dMin=std::min(dMin,den);dMax=std::max(dMax,den);}
            }
            if(dsum>0.5f&&dMax>dMin*kUniRatio){rngs.push_back({(int)m,u,w,dsum});totAll+=dsum;}
        }
        // m降序处理: 后区间先插, 前区间锚点索引不漂移
        std::sort(rngs.begin(),rngs.end(),
                  [](const Rng&a,const Rng&b){return a.m>b.m;});
        for(const Rng&r:rngs){
            int nk=std::max(1,(int)std::lround(24.f*r.dsum/std::max(totAll,1.f)));
            float dStep=r.dsum/(float)(nk+1);
            if(dStep<1.f)continue;   // 份额过小无意义
            float acc=0.f;int placed=0;
            for(int s=r.u;s<r.w&&placed<nk;s++){
                if(inPeakArc(s))continue;
                acc+=dabEst(std::hypot(g[s+1].x-g[s].x,g[s+1].y-g[s].y));
                if(acc>=(float)(placed+1)*dStep){
                    // 等值点落在本弧 → 锚点=弧末端组(每弧至多1锚)
                    anc.insert(anc.begin()+r.m+1+placed,
                               {g[s+1].x/cw,g[s+1].y/ch,g[s+1].p});
                    ancPos.insert(ancPos.begin()+r.m+1+placed,s+1);
                    ancEnd.insert(ancEnd.begin()+r.m+1+placed,s+1);
                    ancKind.insert(ancKind.begin()+r.m+1+placed,(char)K_NORM);
                    ancDup.insert(ancDup.begin()+r.m+1+placed,1);   // 豁免⑥去重
                    placed++;
                }
            }
        }
    }
    // ⑤ 喷枪沉积守恒(#14696/#14701"叠加效果不能丢"): 渲染端每采样段≥1枚dab ⇒ dab枚数
    //    ∝弧数×8段(短弧)或弧长/spacing(长弧), 合并减锚点=减dab=ADD浓度骤降。密度入
    //    压力: 非main锚按格位置Voronoi分区(sideL=rep/sideR=end使簇内弧自然让给main),
    //    p=max(p,min(基线格dab数/合并格dab数,256)) → 渲染端rep=round(p)展开同量单位
    //    dab(无上限, editor_vector.cpp停留展开)。main格空=保持叠加次数N。侧点cell只计
    //    外侧半份: 端点弧main侧4枚由N承载, 计入会稀释连线密度(仿真标定#14701线中段)
    if(air){
        std::vector<size_t> posm;
        for(size_t m=0;m<anc.size();m++)if(ancKind[m]!=K_MAIN)posm.push_back(m);
        for(size_t mi=0;mi<posm.size();mi++){
            size_t m=posm[mi];int pos=ancPos[m];
            int lo=(mi>0)?(ancPos[posm[mi-1]]+pos)/2:0;
            int hi=(mi+1<posm.size())?(pos+ancPos[posm[mi+1]])/2:n-1;
            if(hi<lo)std::swap(lo,hi);
            float baseN=0.f;
            for(int s=lo;s<hi;s++){
                if(inPeakArc(s))continue;
                baseN+=dabEst(std::hypot(g[s+1].x-g[s].x,g[s+1].y-g[s].y));
            }
            float cell=0.f;char k=ancKind[m];
            // (#14710) cell=渲染端该锚点承载格的dab能力**纯比例项**格长/spacing:
            // 旧dabEst口径含8枚/弧下限+1, 但渲染端间距加密只在段dab>1区
            // (max(1,段长×p/spacing))生效 → 短格(密集锚点/RDP折叠)的p补偿
            // 被下限吞掉=丢浓度; 纯比例下渲染下限8×弧数恰与baseN的基线下限
            // 抵消(基线弧数≥合并弧数), 全粒度守恒(merge_sim6验证)。
            auto halfCell=[&](size_t o){
                float dx=(anc[o].x-anc[m].x)*cw,dy=(anc[o].y-anc[m].y)*ch;
                cell+=0.5f*std::hypot(dx,dy)/spacing;
            };
            if(k==K_NORM){
                if(m>0)halfCell(m-1);
                if(m+1<anc.size())halfCell(m+1);
            }else if(k==K_SL){          // 外侧=前一锚(main侧半份不计)
                if(m>0&&ancKind[m-1]!=K_MAIN)halfCell(m-1);
                else if(m>1)halfCell(m-2);
            }else{                      // K_SR: 外侧=后一锚
                if(m+1<anc.size()&&ancKind[m+1]!=K_MAIN)halfCell(m+1);
                else if(m+2<anc.size())halfCell(m+2);
            }
            float dens=baseN/std::max(cell,0.05f);   // (#14710) 下限防0除(旧max(1)=格<spacing丢浓度)
            anc[m].pressure=std::max(anc[m].pressure,std::min(dens,256.f));
        }
    }
    // ⑥ 去重: 相邻<1显示px合并(首尾恒保留, 同位置语义点永不删);
    //    闭合曲线首尾重合去尾(尾点为语义点时保留)
    std::vector<char> outDup;
    for(size_t i=0;i<anc.size();i++){
        if(!out.empty()&&i+1<anc.size()&&!ancDup[i]){
            float dx=(anc[i].x-out.back().x)*cw*kx,dy=(anc[i].y-out.back().y)*ch*ky;
            if(dx*dx+dy*dy<1.f)continue;
        }
        out.push_back(anc[i]);outDup.push_back(ancDup[i]);
    }
    if(closed&&out.size()>=3&&!outDup.back()){
        float dx=(out.front().x-out.back().x)*cw*kx,dy=(out.front().y-out.back().y)*ch*ky;
        if(dx*dx+dy*dy<1.f){out.pop_back();outDup.pop_back();}
    }
}



// (#2830/#2878/#14591/#2896) 矢量图笔迹收尾: 层已是矢量层(实时渲染就绪)。
// 绘制结束一律执行**通用控制点合并链**(vecStrokeMergeAnchors, 所有画笔共用):
// 实时密集锚点/RPC原始点 → 稀疏贝塞尔控制点(几何RDP拟合+压力可插值性判据),
// 然后闭合终化+向下合并; 压力在保留锚点取原始采样值, 段内由渲染端插值复现。
// (#14072-2) useBgColor=右键笔画: 边线色用当前背景色(透明度=背景色alpha);
// bindBrush仅RPC显式bind=true(鼠标右键笔画不自动绑定, 风主令)
// (#2895/#14683风主令) closeMode: 0=自动判定(首尾相接) / 1=**线框终化**(右键功能
// =线框: 按overlay线框口径成形为闭合曲线, 圆/椭圆识别, 压力保留; 成形失败保持
// 原样) / 2=Alt非闭合曲线(强制开放, 锚点仍走通用合并); strokeDurationSec=起笔到释放时长
// (线框快速弧识别用)
void editorFinishVectorStroke(Layer* strokeLayer,
                              const std::vector<std::pair<float,float>>& pts,
                              const std::vector<float>& pressures,
                              bool bindBrush, bool useBgColor,
                              int closeMode, double strokeDurationSec){
    auto&ctx=editorCtx();
    if(!strokeLayer)return;
    int strokeIdx=-1;
    for(size_t i=0;i<ctx.layers.size();i++)
        if(ctx.layers[i].get()==strokeLayer){strokeIdx=(int)i;break;}
    if(strokeIdx<0)return;   // 层已被外部移除(中断清理), 无事可做
    // (#2878) RPC等外部路径层未矢量化: 此处补转(无RT时收尾后由消费方
    // ensureLayerVectorTexture全量重渲; 鼠标路径层已在begin时矢量化)
    if(!strokeLayer->isCurveLayer||!strokeLayer->isVectorLayer){
        strokeLayer->isCurveLayer=true;
        strokeLayer->isVectorLayer=true;
        strokeLayer->pixels.clear();
        strokeLayer->eraseMask.clear();
        strokeLayer->releaseTexture();
        strokeLayer->texDirty=false;
        strokeLayer->dirtyRectValid=false;
    }
    // (#14591) 实时锚点路径判定: 层curveAnchors=绘画中实时渲染输入(密集组序列)
    // +curveStyles=实时样式(editorRenderLiveStroke已填)→样式取起笔定值不重取;
    // (#2896) 锚点仍须按同一份采样数据(pts/pressures)执行合并稀疏化
    bool liveAnchors=strokeLayer->vectorStrokeLive&&
                     !strokeLayer->curveAnchors.empty()&&
                     !strokeLayer->curveStyles.empty();
    // (#2830第九批) 闭合判定: 笔迹首尾相接(圆形/环形拖画)=闭合曲线。
    // 阈值含画笔直径: 首尾距<1.2×笔宽=笔画视觉上已相接(快速拖圆常差
    // 10~20px); 另取max(4px, 路径bbox对角线2.5%)兜底; 未相接=非闭合开放弧。
    bool strokeClosed=false;
    if(pts.size()>=8){
        float x0=1e9f,y0=1e9f,x1=-1e9f,y1=-1e9f;
        for(const auto&p:pts){
            x0=std::min(x0,(float)p.first); x1=std::max(x1,(float)p.first);
            y0=std::min(y0,(float)p.second); y1=std::max(y1,(float)p.second);
        }
        float diag=std::sqrt((x1-x0)*(x1-x0)+(y1-y0)*(y1-y0));
        float dx=(float)pts.back().first-(float)pts.front().first;
        float dy=(float)pts.back().second-(float)pts.front().second;
        float thr=std::max({4.f,diag*0.025f,ctx.brush.size*1.2f});
        strokeClosed=std::sqrt(dx*dx+dy*dy)<thr;
    }
    // (#2896风主令#14692/#14693) 收尾统一执行**通用控制点合并链**
    // (vecStrokeMergeAnchors): 原喷枪专用合并拓展为所有画笔共用, 实时锚点
    // 路径不再"原样复用密集锚点"(每≥2px一个控制点=完全没有利用贝塞尔特性
    // 与压力参数的根因); RPC等外部路径与本链同源。像素模式不合并(#14694:
    // editorFinishPixelStroke独立烧录像素层, 锚点不持久)。
    // Ctrl矩形(closeMode=3)例外: 实时4角锚点原样复用(#14687松手零跳变)
    if(!(liveAnchors&&closeMode==3)){
        // 样式: 实时路径=起笔定(liveSt已写入curveStyles, 右键=背景色#14072-2);
        // RPC等外部路径=当前画笔参数(+右键背景色)
        Layer::VectorStyle st=(liveAnchors&&!strokeLayer->curveStyles.empty())
                              ?strokeLayer->curveStyles[0]:vectorStyleFromBrush(ctx);
        if(!liveAnchors&&useBgColor){
            memcpy(st.color,ctx.gradient.c2,4);
            st.opacity=ctx.gradient.c2[3]/255.f;
        }
        std::vector<Layer::CurvePt> anchors;
        vecStrokeMergeAnchors(pts,pressures,st,strokeClosed,anchors);
        // 有效性保护: 闭合曲线需≥3锚点(layerVectorData口径), 合并后不足=退
        // 开放曲线(2锚点有效, 笔迹不消失)
        if(strokeClosed&&anchors.size()<3)strokeClosed=false;
        strokeLayer->curveAnchors={anchors};
        strokeLayer->curveIsRect={false};
        strokeLayer->curveInverted={false};
        strokeLayer->curveStyles={st};
    }
    strokeLayer->curveOpen={strokeClosed?0:1};

    // (#2895/#14687风主令) Ctrl起笔右键=矩形矢量线框: 实时渲染输入(起笔点→
    // 释放点的矩形锚点)原样终化=isRect直角闭合, 松手零跳变; 边线样式=起笔定
    // (右键=背景色)。矩形过小(低于画线框最小直径)或非矩形(点按)=退自由闭合终化
    if(closeMode==3){
        float cw=(float)ctx.canvasW,ch=(float)ctx.canvasH;
        auto&v=g_viewer;
        float kx=(v.dimsLoaded)?v.baseW*v.scale/cw:1.f, ky=(v.dimsLoaded)?v.baseH*v.scale/ch:1.f;
        float x0=1e9f,y0=1e9f,x1=-1e9f,y1=-1e9f;
        if(!strokeLayer->curveAnchors.empty())
            for(const auto&a:strokeLayer->curveAnchors[0]){
                x0=std::min(x0,a.x*cw); x1=std::max(x1,a.x*cw);
                y0=std::min(y0,a.y*ch); y1=std::max(y1,a.y*ch);
            }
        float maxDim=std::max((x1-x0)*kx,(y1-y0)*ky);
        if(strokeLayer->curveAnchors.size()==1&&strokeLayer->curveAnchors[0].size()==4&&
           maxDim>=g_config.sbRmbDrawMinDiameter&&(x1-x0)>1e-3f&&(y1-y0)>1e-3f){
            strokeLayer->curveIsRect={true};
            strokeLayer->curveInverted={false};
            strokeLayer->curveOpen={0};
            g_viewer.showToast(_("已添加矩形线框"));
        }else closeMode=1;
    }
    // (#2895/#14683风主令) 线框终化(closeMode=1): 锚点替换为与画线框同一条
    // 成形口径的结果并强制闭合(压力=最近原始笔迹点保留浓度); 成形失败
    // (点按/低于最小直径)保持原样=笔迹不消失
    if(closeMode==1){
        std::vector<Layer::CurvePt> wf; int wfKind=WireframeFit::None;
        // (#14731) air=喷枪(curveStyles[0]=合并链已写入的终化样式): 成形结果
        // 覆盖通用合并输出→须补浓度守恒(回查聚合压力+densify密度补偿)
        bool wfAir=!strokeLayer->curveStyles.empty()&&
                   strokeLayer->curveStyles[0].shape==2;
        if(wireframeStrokeAnchors(pts,pressures,strokeDurationSec,wfAir,wf,wfKind)){
            if(wfAir)vecStrokeDensifyWireframe(wf,pts,strokeLayer->curveStyles[0]);
            strokeLayer->curveAnchors={wf};
            strokeLayer->curveIsRect={false};
            strokeLayer->curveInverted={false};
            strokeLayer->curveOpen={0};
            if(wfKind==WireframeFit::Circle)g_viewer.showToast(_("已添加圆形"));
            else if(wfKind==WireframeFit::Ellipse)g_viewer.showToast(_("已添加椭圆"));
        }
    }
    // 收尾: 清进行中标志→签名生效, 消费方(显示/保存/合成)ensureLayerVector
    // Texture幂等重渲(渲染输入=实时锚点→与绘画中最后一帧同款渲染零跳变)
    strokeLayer->vectorStrokeLive=false;
    // 向下合并: 仅紧邻下方为矢量线框图层时合并(#14072-4: 中间隔着像素/
    // 蒙版/普通线框层=不合并, 自立保持图层遮挡关系 — 跨层合并会把笔迹
    // 挪到下方矢量层, 破坏与中间像素层的遮挡)
    int target=-1;
    for(int i=strokeIdx-1;i>=0;i--){
        const Layer* l=ctx.layers[i].get();
        if(!l)continue;
        if(l->isCurveLayer&&l->isVectorLayer)target=i;
        break;   // 只看第一个有效层: 非矢量线框=不跨类型合并
    }
    if(target>=0){
        editorMergeCurveLayers(ctx.layers[target].get(),strokeLayer);
        // (#2872-2) bindBrush仅RPC显式bind=true; 鼠标右键笔画不自动绑定(风主令)
        if(bindBrush&&!ctx.layers[target]->curveStyles.empty())
            ctx.layers[target]->curveStyles.back().brushBound=true;
        // (#2878) 笔迹层RT释放(内容已并入host层, host签名变化触发全量重渲)
        releaseLayerVectorTexture(*strokeLayer);
        ctx.deleteLayer(strokeIdx);   // 选中/多选索引已内部修正
    }else{
        // (#14072-3) 自立命名: 承载层创建时已预命名标准"矢量图<id>"(begin),
        // 已是标准矢量图名则不重命名(nextVectorLayerName扫描含自身会把
        // 矢量图N误改成矢量图N+1 — 名字翻倍bug); 非标准名(RPC临时名等)才命名
        if(!isStdLayerName(_("矢量图"),strokeLayer->name))
            strokeLayer->name=ctx.ensureUniqueName(layerPagePrefix(strokeLayer->page)+
                nextVectorLayerName(ctx,true),strokeIdx);   // 自立=矢量线框图层(#2944 保留页前缀)
        if(bindBrush&&!strokeLayer->curveStyles.empty())
            strokeLayer->curveStyles[0].brushBound=true;   // (#14072-2) 仅RPC显式bind
        // (#16090风主令) 自立笔迹层=新图层: 加入选中集(原选中层保持, active不夺 —
        // sanitizeSelection要求active∈集合, 原active不在集合时一并纳入)
        ctx.multiSelectIndices.insert(strokeIdx);
        if(!ctx.multiSelectIndices.count(ctx.activeLayerIdx))
            ctx.multiSelectIndices.insert(ctx.activeLayerIdx);
        ctx.sanitizeSelection();
    }
    syncOverlayFromCurveLayers();            // 层结构变化必须同步overlay
    ctx.markDirty();g_viewer.needsUpdate=true;
    pushHistorySnapshot();
}

// (#2830/#2878/#14591) 笔迹承载层: 新建并**即时RT化** — 矢量模式=实时
// 锚点渲染(editorRenderLiveStroke直渲vectorTex), 像素模式=统一链组序列
// 渲染(editorRenderLiveGrp直渲vectorTex); 显示走vectorStrokeLive直通
// (像素/矢量同链; 像素模式at=目标层上方, 矢量模式at=顶层)。
// 返回nullptr=失败(画布未就绪/GPU未就绪)
// (#14332风主令) 新画的矢量图曲线=最上层: 承载层插入图层栈顶
// (收尾向下合并仅看紧邻下方=原顶层矢量线框层, 合并结果仍在顶部)
static Layer* editorBeginVectorStrokeLayer(int at=-1, const char* name=nullptr){
    auto&ctx=editorCtx();
    auto* B=render::g_backend;
    if(ctx.canvasW<=0||ctx.canvasH<=0||!B)return nullptr;
    // (#16090风主令) 笔迹承载层创建不改选中/活动层(addLayerAt副作用: 强制
    // active=新层+清多选): 保存原态, 建层后按实际插入位置重定位恢复 —
    // 新笔迹不夺选中(风主令: 画笔新笔迹不应改变选中图层)
    const int oldActive=ctx.activeLayerIdx;
    const std::set<int> oldSel=ctx.multiSelectIndices;
    Layer* nl=ctx.addLayerAt(at<0?(int)ctx.layers.size():at,
                             name?name:nextVectorLayerName(ctx,true));
    if(!nl)return nullptr;
    int insIdx=-1;
    for(size_t i=0;i<ctx.layers.size();i++)
        if(ctx.layers[i].get()==nl){insIdx=(int)i;break;}
    const auto remap=[&](int i){return (insIdx>=0&&i>=insIdx)?i+1:i;};
    ctx.activeLayerIdx=remap(oldActive);
    ctx.multiSelectIndices.clear();
    for(int i:oldSel)ctx.multiSelectIndices.insert(remap(i));
    ctx.sanitizeSelection();
    nl->isCurveLayer=true;
    nl->isVectorLayer=true;
    nl->pixels.clear(); nl->pixels.shrink_to_fit();   // 矢量层无像素语义(省内存)
    nl->eraseMask.clear();
    // RT: 画布1:1(vectorTex标准口径; 增量dab直画于此)
    render::TexHandle rt=(render::TexHandle)nl->vectorTexHandle;
    if(rt==render::INVALID_TEX||nl->vectorTexW!=ctx.canvasW||nl->vectorTexH!=ctx.canvasH){
        if(rt!=render::INVALID_TEX)B->destroyTexture(rt);
        rt=B->createStagingTexture(ctx.canvasW,ctx.canvasH);
        if(rt==render::INVALID_TEX)return nullptr;
        nl->vectorTexHandle=(uint32_t)rt;
        nl->vectorTexW=ctx.canvasW; nl->vectorTexH=ctx.canvasH;
    }
    nl->vectorSig=0;   // 进行中: 收尾锚点填充后由消费方ensure全量重渲(幂等)
    nl->vectorStrokeLive=true;   // (#2878) 显示/合成链直通RT(签名重建=清空增量笔迹)
    if(B->beginPaintTarget(rt)){B->clearCurrentTarget(0,0,0,0);B->endPaintTarget();}
    return nl;
}

// (#2830) 矢量图画笔中断清理: 弃孤儿笔迹承载层(无历史无回读, 直接删)
// (s_paint状态由调用方一并复位: 此处位于s_paint定义之前不可引用)
static void editorCleanupVectorStroke(){
    if(!s_vecStroke.active&&!s_vecStroke.layer)return;
    auto&ctx=editorCtx();
    if(s_vecStroke.layer){
        s_vecStroke.layer->vectorStrokeLive=false;   // (#2878) 保险清标志(删除前)
        for(size_t i=0;i<ctx.layers.size();i++){
            if(ctx.layers[i].get()==s_vecStroke.layer){
                s_vecStroke.layer=nullptr;   // 先置空防deleteLayer后悬垂
                // (#2878) 释放矢量RT(~Layer不释放GPU资源, 防孤儿层泄漏)
                releaseLayerVectorTexture(*ctx.layers[i]);
                ctx.deleteLayer((int)i);
                break;
            }
        }
        s_vecStroke.layer=nullptr;
    }
    s_vecStroke.active=false;
    s_vecStroke.pts.clear();
}

// (#2759/#13506) 参与层结构信息: 与syncOverlayFromCurveLayers的overlay展开同口径
// (参与=visible||选中; 只计锚点数>=3的曲线 — <3锚点的曲线不进overlay也不计数,
//  杜绝"计数含<3而overlay排除"的结构错位)。sig检测参与集被外部改变(面板选中/眼睛/
//  图层增删重排/复制/导入): 变化即强制重建overlay对齐(层=权威数据源)。
struct CurvePartInfo {
    uint64_t sig=0;        // (histId,曲线数)序列哈希
    int totalCurves=0;     // 参与层有效曲线总数
};
static CurvePartInfo curveParticipationInfo(const EditorContext&ctx){
    CurvePartInfo info;
    for(int li=0;li<(int)ctx.layers.size();li++){
        const Layer*l=ctx.layers[li].get();
        if(!l||!l->isCurveLayer||!curveLayerActive(ctx,li))continue;
        int n=0;
        for(size_t ci=0;ci<l->curveAnchors.size();ci++)if(layerCurveValid(l,ci))n++;
        if(n<=0)continue;   // 无有效曲线的层不入签名
        info.totalCurves+=n;
        uint64_t id=l->histId?l->histId:(uint32_t)(li+1);
        info.sig=(info.sig*1315423911ull+id)*1000003ull+(uint64_t)n;
        info.sig^=info.sig>>29;
    }
    return info;
}

// 从curve图层重建overlay曲线(用于合并/undo/redo后同步)
static void syncOverlayFromCurveLayers(){
    auto&ctx=editorCtx();
    auto&curves=g_overlay.currentCurves();
    curves.clear();
    for(int li=0;li<(int)ctx.layers.size();li++){
        if(!curveLayerActive(ctx,li))continue;
        Layer* lyr=ctx.layers[li].get();
        for(size_t ci=0;ci<lyr->curveAnchors.size();ci++){
            const auto&curvePts=lyr->curveAnchors[ci];
            if(!layerCurveValid(lyr,ci))continue;   // (#2820) open曲线2锚点即有效
            BezierCurve bc;
            bc.anchors.reserve(curvePts.size());
            for(const auto&pt:curvePts)bc.anchors.push_back({pt.x,pt.y});
            bc.isRect=(ci<lyr->curveIsRect.size())?lyr->curveIsRect[ci]:false;
            bc.inverted=(ci<lyr->curveInverted.size())?lyr->curveInverted[ci]:false;
            bc.open=(ci<lyr->curveOpen.size())?(lyr->curveOpen[ci]!=0):false;
            curves.push_back(std::move(bc));
        }
    }
    int visCurveTotal=0;
    for(int li=0;li<(int)ctx.layers.size();li++){
        if(!curveLayerActive(ctx,li))continue;
        for(size_t ci=0;ci<ctx.layers[li]->curveAnchors.size();ci++)
            if(layerCurveValid(ctx.layers[li].get(),ci))visCurveTotal++;  // (#2759/#2820) 口径与overlay展开一致
    }
    s_lastTotalCurves=visCurveTotal;
    {   // (#2759) 结构基线同步: 重建后overlay与层结构一致
        CurvePartInfo part=curveParticipationInfo(ctx);
        s_prevPartSig=part.sig;
        s_prevPartTotal=part.totalCurves;
    }
    s_curveMaskDirty=true;
    g_overlay.resetInteraction();
    // (#2749) 锚点已变: 即时重建蒙版+选区(不再等画布侧消费, 面板操作同帧生效)
    s_curveMaskDirty=false;
    rebuildCurveMasksFromAnchors();
    // (#2759/#13506) overlay内容已变: 强制下一帧重绘(可见性/选中切换即时反映)
    g_viewer.needsUpdate=true;
}

// (#3318) 矢量图层摆放烘焙收尾(UI链统一入口): 烘焙链执行后必须层=权威重建
// overlay — 否则下一帧 overlay→层 锚点回写会把烘焙后的锚点覆盖回overlay旧值。
void editorVectorBakePlacementChainSync(int layerIdx) {
    auto&ctx=editorCtx();
    if(layerIdx<0||layerIdx>=(int)ctx.layers.size())return;
    Layer*l=ctx.layers[layerIdx].get();
    if(!l||!l->isVectorLayer)return;
    editor::editorVectorBakePlacementChain(ctx,layerIdx);
    syncOverlayFromCurveLayers();
}

// (#3318) 层=权威重建overlay导出: 继承物化(layer.inherit RPC)等外部入口改层
// 锚点后收尾用 — 缺此同步时每帧overlay→层回写覆盖物化结果(#3052既有洞补齐)。
void editorSyncOverlayPublic() {
    syncOverlayFromCurveLayers();
}

// (#2749/#2849) 锚点→eraseMask+编辑选区 — 纯GPU光栅化(rasterizeCurveAnchorsToRT,
// #2849风主令: 矢量光栅化禁止CPU逐像素重复实现/同步回读): GPU R8 RT直接挂
// maskTexHandle(GPU权威, 编辑范围限制/线框范围显示即刻生效), CPU持久副本
// (eraseMask/选区mask, undo/保存/选区显示缓存消费)异步落地(curveMaskQueue*)。
// 跳过文字mask图层(其eraseMask由renderTextToMask直接写入)。
// (#2759/#13506风主裁决) 可见性唯一作用=内容显示, 不影响功能:
// 蒙版内容(eraseMask)对**所有**线框层(含隐藏)保持与锚点一致 — 隐藏层的
// 锚点经多选移动等变化时其mask照样重建(范围限制等功能持续有效);
// 编辑选区(范围)只由**选中**的线框图层派生(含隐藏, #2756语义)。
static void rebuildCurveMasksFromAnchors(){
    auto&ctx=editorCtx();
    auto*B=render::g_backend;
    std::vector<Layer*> maskLayers;   // 参与内容重建的线框层(含隐藏; 页归属文档=仅当前显示页)
    std::vector<Layer*> selLayers;    // 派生编辑选区的线框层(仅选中, 含隐藏)
    for(int li=0;li<(int)ctx.layers.size();li++){
        Layer*cl=ctx.layers[li].get();
        if(!cl||!cl->isCurveLayer)continue;
        // (#14960 规则5·惰性资源) 只有当前显示页的线框层参与mask光栅化;
        // 非显示层已释放副本, 成为显示页时按锚点幂等重建
        // (#15184) 组隐藏层同已释放口径(组显示时按需幂等重建)
        if(!layerOnDisplayPage(ctx,cl))continue;
        if(!groupOnDisplay(ctx,cl))continue;
        maskLayers.push_back(cl);
        if(ctx.isLayerSelected(li))selLayers.push_back(cl);
    }
    for(auto*cl:maskLayers){
        if(cl->isTextMask)continue; // 文字mask图层不参与曲线mask重建
        if(cl->eraseMask.size()!=(size_t)ctx.canvasW*ctx.canvasH){
            cl->initEraseMask();
        }
        // (#2921) 矢量图图层: 隐式像素蒙版=完整矢量渲RGBA的alpha通道(替代
        // 闭合线框光栅化 — 反相挖孔/非闭合边线等矢量语义已含于渲染输出)。
        // 羽化掺入签名: 羽化参数变化→蒙版重应用(普通线框路径下次rebuild生效)。
        if(cl->isVectorLayer){
            uint64_t vsig=layerVectorSignature(*cl);
            uint64_t fsig=(uint64_t)(int)std::lround(ctx.selectionFeather*64.f);
            uint64_t key=vsig^(fsig*0x9E3779B97F4A7C15ull);
            if(key==cl->maskVecSig&&(vsig==0||cl->maskTexHandle))
                continue;   // 幂等: 蒙版已是当前签名+羽化产物
            render::TexHandle vecTex=B
                ?(render::TexHandle)ensureLayerVectorTexture(*cl,ctx.canvasW,ctx.canvasH)
                :(render::TexHandle)0;
            render::TexHandle rt=(vecTex&&vecTex!=render::INVALID_TEX)
                ?vectorAlphaMaskRT(vecTex,ctx.canvasW,ctx.canvasH,ctx.selectionFeather)
                :render::INVALID_TEX;
            if(rt!=render::INVALID_TEX){
                if(cl->maskTexHandle&&(render::TexHandle)cl->maskTexHandle!=rt)
                    B->destroyTexture((render::TexHandle)cl->maskTexHandle);
                cl->maskTexHandle=(uint32_t)rt;   // GPU权威(R8, 范围限制/显示直用)
                ++cl->maskRev;                    // 蒙版代数: 消费方重渲+回读token
                cl->maskTexDirty=false;
                cl->maskVecSig=key;
                curveMaskQueueReadback(cl);       // eraseMask CPU副本异步落地(undo/保存)
            }else if(vsig==0){
                // 矢量无有效数据(签名0): 空mask语义 — CPU清零+GPU侧重建全零
                // 纹理(maskTexDirty路径), 与普通线框infos.empty()口径一致
                std::fill(cl->eraseMask.begin(),cl->eraseMask.end(),0);
                if(cl->maskTexHandle&&B){
                    B->destroyTexture((render::TexHandle)cl->maskTexHandle);
                    cl->maskTexHandle=0;
                }
                cl->maskTexDirty=true;   // uploadMaskTexture按全零eraseMask建纹理
                cl->maskVecSig=key;
            }else{
                // GPU未就绪(渲/提取shader后台编译/RT创建失败): 保留旧mask, 下帧重试
                s_curveMaskDirty=true;
            }
            cl->texDirty=true;
            cl->markFullChange();
            cl->invalidateMaskDirtyRect();
            continue;
        }
        // 锚点打包(归一化, 同旧口径)
        std::vector<std::vector<ImVec2>> anchors;
        std::vector<char> isRect, isInverted, isOpen;
        anchors.reserve(cl->curveAnchors.size());
        for(size_t ci=0;ci<cl->curveAnchors.size();ci++){
            const auto&pts=cl->curveAnchors[ci];
            std::vector<ImVec2> a;
            a.reserve(pts.size());
            for(const auto&pt:pts)a.push_back({pt.x,pt.y});
            anchors.push_back(std::move(a));
            isRect.push_back((ci<cl->curveIsRect.size())&&cl->curveIsRect[ci]?1:0);
            isInverted.push_back((ci<cl->curveInverted.size())&&cl->curveInverted[ci]?1:0);
            isOpen.push_back((ci<cl->curveOpen.size())&&cl->curveOpen[ci]?1:0);
        }
        // (#2849) 纯GPU: 锚点→画布空间R8覆盖RT(语义/面积降序组合/反相挖孔/
        // 羽化selectionFeather全同旧CPU实现, 见rasterizeCurveAnchorsToRT)
        bool anyCurve=false;
        render::TexHandle rt=B?rasterizeCurveAnchorsToRT(anchors,isRect,isInverted,
                                    ctx.canvasW,ctx.canvasH,ctx.selectionFeather,
                                    &anyCurve,&isOpen)
                              :render::INVALID_TEX;
        if(rt!=render::INVALID_TEX){
            if(cl->maskTexHandle&&(render::TexHandle)cl->maskTexHandle!=rt)
                B->destroyTexture((render::TexHandle)cl->maskTexHandle);
            cl->maskTexHandle=(uint32_t)rt;   // GPU权威(R8, 范围限制/显示直用)
            ++cl->maskRev;                    // 蒙版代数: 消费方重渲+回读token
            cl->maskTexDirty=false;
            curveMaskQueueReadback(cl);       // eraseMask CPU副本异步落地(undo/保存)
        }else if(anyCurve){
            // GPU未就绪(shader后台编译中): 保留旧mask, 下帧重试(7080脏标志消费)
            s_curveMaskDirty=true;
        }else{
            // 无有效闭合曲线(全非闭合/锚点不足): 空mask语义 — CPU清零+GPU侧
            // 重建全零纹理(maskTexDirty路径), 与旧CPU实现infos.empty()口径一致
            std::fill(cl->eraseMask.begin(),cl->eraseMask.end(),0);
            if(cl->maskTexHandle&&B){
                B->destroyTexture((render::TexHandle)cl->maskTexHandle);
                cl->maskTexHandle=0;
            }
            cl->maskTexDirty=true;   // uploadMaskTexture按全零eraseMask建纹理
        }
        cl->texDirty=true;
        cl->markFullChange();
        cl->invalidateMaskDirtyRect();
    }
    // 重建编辑选区: (#2756风主令#13500) 选区只由**选中**线框层派生(隐藏与否
    // 无关); 未选中线框不构成范围。旧CPU逐层全量覆盖=最上层有效mask层胜出。
    // 无选中线框时: 曲线派生的选区清除(范围随之失效), 像素工具选区保持不变。
    if(selLayers.empty()){
        if(ctx.selection.fromCurves) ctx.selection.clear();
        return;
    }
    Layer* top=nullptr;   // 自上而下首个有效mask层(末层胜出语义)
    for(auto it=selLayers.rbegin();it!=selLayers.rend();++it){
        if((*it)->maskTexHandle||(*it)->hasEraseMask()){top=*it;break;}
    }
    if(!top){
        // 选中线框全无有效mask: 曲线派生选区=空(旧anySel=false口径)
        ctx.selection.reset(ctx.canvasW,ctx.canvasH);
        ctx.selection.fromCurves=true;
        return;
    }
    // (#2849) 选区在GPU纹理上完成: 清零selRT+maskCombinePass并集(=拷贝, 层级
    // inverted取反), CPU副本异步落地(version落地帧再递增 — 过渡帧沿用旧selTex)
    if(!B){s_curveMaskDirty=true;return;}
    if(top->maskTexDirty||!top->maskTexHandle)top->uploadMaskTexture();
    render::TexHandle src=(render::TexHandle)top->maskTexHandle;
    render::TexHandle selRT=src!=render::INVALID_TEX
        ?B->createMaskTexture(ctx.canvasW,ctx.canvasH):render::INVALID_TEX;
    bool ok=selRT!=render::INVALID_TEX;
    if(ok){
        if(B->beginPaintTarget(selRT)){
            B->clearCurrentTarget(0.f,0.f,0.f,0.f);
            B->endPaintTarget();
            ok=B->maskCombinePass(selRT,src,1,top->inverted);
        }else ok=false;
    }
    if(ok){
        if(ctx.selection.w!=ctx.canvasW||ctx.selection.h!=ctx.canvasH||
           (int)ctx.selection.mask.size()!=ctx.canvasW*ctx.canvasH)
            ctx.selection.reset(ctx.canvasW,ctx.canvasH);   // 尺寸变才重置(旧mask保活至落地)
        ctx.selection.fromCurves=true;
        ctx.selection.isEmpty=false;   // 乐观: 落地帧扫描修正(2帧窗口无人工操作可达)
        curveSelectionQueueReadback(selRT,ctx.canvasW,ctx.canvasH);   // token内部自增
    }else{
        if(selRT!=render::INVALID_TEX)B->destroyTexture(selRT);
        s_curveMaskDirty=true;   // 选区GPU未就绪: 下帧重试
    }
}

static bool s_frameBuilt=false;

// ── 面板状态 ──
struct PaintState{bool painting=false;float lx=0,ly=0;double lastPaintTime=0;float offX=0,offY=0;
    // GPU画笔: 追踪上次已绘制的GPU坐标
    bool gpuActive=false;        // 正在使用GPU画笔
    float gpuLX=0,gpuLY=0;       // 上次GPU绘制坐标(画布像素坐标)
    // 多图层绘制目标集(需求#2734-4/5): 选中且未锁定的像素图层, 笔迹开始时捕获
    std::vector<Layer*> gpuLayers;
    Layer* gpuLayer=nullptr;     // 首目标(旧代码引用兼容/悬垂防护)
    bool gpuErase=false;         // 是否擦除模式
    uint64_t group=0;            // 本次笔迹组id: N条PendingStroke全部落地后一次undo
    render::TexHandle clipTex=render::INVALID_TEX; // 范围∩选区裁剪纹理(笔迹开始时捕获)
    // (#14080) 像素笔迹新图层流程: dab实时画在透明新层(画布恒等对齐, 透明度
    // 有效 — Krita式MAX-alpha混合在透明底上语义正确), 释放时合并回目标层
    Layer* strokeLayer=nullptr;      // 笔迹承载层(画完合并, 无undo不残留)
    std::vector<Layer*> origTargets; // 笔迹开始时捕获的原始目标集(合并目的地)
    // (#2830) 像素承载层选中态隔离: addLayerAt会改activeLayerIdx+清多选,
    // 承载层是临时层, 弃层后须恢复画笔开始前的选中态(否则连续笔迹漂移目标层)
    int preCarrierActive=-1;
    std::set<int> preCarrierSel;
    // (#2878/#14591统一链) 像素模式实时组序列(与矢量模式**同一渲染链**:
    // vecStrokeAddGrp+editorRenderLiveGrp直渲承载层vectorTex; clip/cmask=
    // 像素链选区/通道语义); 旧dab链重放字段(segEnds/segPress/strokeSeed/
    // dabRem)废除
    std::vector<VecGrp> pxGrps;       // 组序列(≥2px采样, 同位置合并压力累加)
    Layer::VectorStyle pxLiveSt{};    // 实时渲染样式(起笔定)
    float idleT=0.f;                  // (#14519) 喷枪静止累积计时(统一链像素模式)
};
static PaintState s_paint;
// 笔迹组id发生器: 每次笔迹开始+1; 组内多图层共享, 组清空时统一pushHistory
static uint64_t s_strokeGroupCtr = 0;

// 图层缩放参数: 合并到Move工具的滚轮缩放
static float s_layerScaleSpeed = 10.f; // 滚轮缩放步进像素 (1~100, 默认10)

// 另存为文件路径 (持久化到内存, 空时需要先浏览)
static std::string s_saveAsPath;
// GPU画笔: Krita-style dab spacing
// CPU计算dab位置(仅浮点运算), GPU渲染所有dab像素
// 沿路径以spacing=radius*0.1间距放置dab, 保证笔迹完全连续
static float s_remDist = 0.f; // 跨帧残留距离
static float s_accumDabs = 0.f; // 喷枪/粉笔静止时基于时间的dab累积器

// 当前笔画dab包围盒(undo增量+gpuPaintEnd区域回读用)
// dab覆盖半径=2*radius(quad half-size=2*radius), 见render_backend_dx11 paintDabs
static bool s_strokeBoundsValid = false;
static float s_strokeMinX=0, s_strokeMinY=0, s_strokeMaxX=0, s_strokeMaxY=0;
static float s_strokeRadius = 0.f; // 本笔画最大dab半径

static void strokeBoundsBegin() {
    s_strokeBoundsValid = false;
    s_strokeRadius = 0.f;
}
static void strokeBoundsAdd(float x, float y, float radius) {
    float cov = radius * 2.f; // quad覆盖半径=2*radius
    if (!s_strokeBoundsValid) {
        s_strokeMinX = x - cov; s_strokeMinY = y - cov;
        s_strokeMaxX = x + cov; s_strokeMaxY = y + cov;
        s_strokeBoundsValid = true;
    } else {
        s_strokeMinX = std::min(s_strokeMinX, x - cov);
        s_strokeMinY = std::min(s_strokeMinY, y - cov);
        s_strokeMaxX = std::max(s_strokeMaxX, x + cov);
        s_strokeMaxY = std::max(s_strokeMaxY, y + cov);
    }
    s_strokeRadius = std::max(s_strokeRadius, radius);
}

// GPU选区纹理: 从EditorContext::selection上传到GPU, 供画笔shader裁剪
static render::TexHandle s_selTex = render::INVALID_TEX;
static int s_selTexW = 0, s_selTexH = 0;
static uint32_t s_selTexVersion = 0;

// 获取或更新选区GPU纹理, 无选区时返回INVALID_TEX
// (#2740) 导出(去static): 范围蒙版GPU管线(editor_paint buildCanvasClipRT)共用
render::TexHandle getSelectionTexture() {
    auto& ctx = editorCtx();
    if (!ctx.selection.hasSelection() || ctx.canvasW <= 0 || ctx.canvasH <= 0) {
        return render::INVALID_TEX;
    }
    // 选区变化(version不匹配)时重建纹理
    if (s_selTexVersion != ctx.selection.version ||
        s_selTexW != ctx.canvasW || s_selTexH != ctx.canvasH ||
        s_selTex == render::INVALID_TEX) {
        if (s_selTex != render::INVALID_TEX && render::g_backend) {
            render::g_backend->destroyTexture(s_selTex);
            s_selTex = render::INVALID_TEX;
        }
        if (render::g_backend) {
            // selection.mask是灰度数组, 转为RGBA (A=mask值)
            std::vector<uint8_t> selRGBA((size_t)ctx.canvasW * ctx.canvasH * 4);
            for (size_t i = 0; i < (size_t)ctx.canvasW * ctx.canvasH; i++) {
                selRGBA[i*4+0] = 0;
                selRGBA[i*4+1] = 0;
                selRGBA[i*4+2] = 0;
                selRGBA[i*4+3] = ctx.selection.mask[i];
            }
            s_selTex = render::g_backend->createTexture(selRGBA.data(), ctx.canvasW, ctx.canvasH);
            s_selTexW = ctx.canvasW;
            s_selTexH = ctx.canvasH;
            s_selTexVersion = ctx.selection.version;
        }
    }
    return s_selTex;
}

// 压感笔当前压力(0..1, 平滑后); 非笔接触(触摸/鼠标)=满压1.0
static float editorPenPressure() {
#ifdef _WIN32
    return ptrinput::penInContact() ? ptrinput::penPressure() : 1.f;
#else
    return 1.f;
#endif
}

// CPU路径用: 有效作用Selection = 当前选区 ∩ 范围(无范围时即当前选区)
// (#2740) 纯GPU: buildCanvasClipRT(R8交集RT)→单次回读→memcpy落地(持久层
// 数据整理); CPU零逐像素min。无范围=直接返回当前选区(原逻辑)。
// curveOnly(#2750-4): 范围仅来自选中线框图层(蒙版层为编辑目标时)。
static Selection buildClipSelection(EditorContext& ctx, bool curveOnly = false) {
    render::TexHandle clipRT = buildCanvasClipRT(ctx, curveOnly);
    if (clipRT == render::INVALID_TEX) return ctx.selection;
    auto* B = render::g_backend;
    Selection out;
    out.reset(ctx.canvasW, ctx.canvasH);
    static thread_local std::vector<uint8_t> tmp;
    tmp.resize((size_t)ctx.canvasW * ctx.canvasH);
    B->readbackTexture(clipRT, tmp.data(), 0, 0, ctx.canvasW, ctx.canvasH);
    B->destroyTexture(clipRT);
    memcpy(out.mask.data(), tmp.data(), tmp.size());
    for (uint8_t v : out.mask)
        if (v) { out.isEmpty = false; break; }   // 非空=限制作用范围
    return out;
}

// GPU路径用: 范围∩选区裁剪纹理; 无范围时退化为纯选区纹理(原逻辑)
// 注意: 有范围时每次调用重建纹理(笔迹开始时调用一次, 笔迹期间复用)
// (#2740) 纯GPU: buildCanvasClipRT(R8)→RGBA(A=强度)中转(maskUnionPass
// dst=RGBA仅写A) — paintDabs/paintGradient的selTex采样约定RGBA取.a
// (brush_ps.hlsl), R8直喂.a恒=1会失效; CPU零逐像素交集。
static render::TexHandle s_rangeClipTex = render::INVALID_TEX;
// curveOnly(#2750-4): 蒙版层为画笔编辑目标时范围限制仅来自选中线框图层
static render::TexHandle getRangeClipTexture(EditorContext& ctx, bool curveOnly = false) {
    if (!render::g_backend || ctx.canvasW <= 0 || ctx.canvasH <= 0)
        return render::INVALID_TEX;
    if (s_rangeClipTex != render::INVALID_TEX) {
        render::g_backend->destroyTexture(s_rangeClipTex);
        s_rangeClipTex = render::INVALID_TEX;
    }
    render::TexHandle clipRT = buildCanvasClipRT(ctx, curveOnly);
    if (clipRT == render::INVALID_TEX) return getSelectionTexture();   // 无范围=纯选区
    // R8→RGBA(A=强度): 全0底+maskUnionPass写A(自动取.r)
    render::TexHandle rgba = render::g_backend->createStagingTexture(ctx.canvasW, ctx.canvasH);
    if (rgba) {
        render::g_backend->beginPaintTarget(rgba);
        render::g_backend->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
        render::g_backend->endPaintTarget();
        render::g_backend->maskUnionPass(rgba, clipRT);
    }
    render::g_backend->destroyTexture(clipRT);
    s_rangeClipTex = rgba;
    return s_rangeClipTex;
}

// dab位置计算(单次, 需求#2734-4): 推进s_remDist/s_accumDabs全局间距状态
// 多图层绘制共享同一dab序列, 状态只推进一次保证各层笔迹一致
// (#14072-1) 核心抽出(状态可注入): 矢量边线渲染与像素笔迹复用同一放置流程
static void strokeComputeDabsImpl(float lx, float ly, float cx, float cy,
                                  float radius, int shape, float opacity, float flow,
                                  bool idleAccum, float& remDist, float& accumDabs,
                                  std::vector<float>& dabX, std::vector<float>& dabY,
                                  float& dabOpacity, float spacingOverride = 0.f) {
    // 画笔不受帧率影响: dab仅按距离放置, 不按时间
    // 圆形/斜条/粉笔: MAX alpha blend, 紧密间距, 不累积
    // 喷枪(shape==2): 颗粒喷洒, ADD alpha累积, 静止时也累积
    bool isParticle = (shape == 2); // 仅喷枪走颗粒ADD路径
    bool accumOnIdle = idleAccum && (shape == 2); // 喷枪静止时累积(静态渲染关)
    float dx = cx - lx, dy = cy - ly;
    float segLen = std::sqrt(dx*dx + dy*dy);
    float spacing;
    if (spacingOverride > 0.f) {
        // (#14072-8) 矢量纹理边线: 加密间距保证dab重叠数足以无缝覆盖
        spacing = spacingOverride;
        dabOpacity = opacity * flow;
    } else if (isParticle) {
        // 喷枪: 宽间距让累积与移动速度相关
        spacing = std::max(1.0f, radius * 0.25f);
        dabOpacity = opacity;
    } else {
        // 圆形/斜条/粉笔: 紧密间距, MAX blend
        // 粉笔的颗粒感来自shader内per-dab种子的discard, 不靠累积
        spacing = std::max(0.1f, radius * 0.1f);
        dabOpacity = opacity * flow;
    }

    if (segLen < 0.001f) {
        if (accumOnIdle) {
            // 喷枪: 静止时基于时间累积 (帧率独立)
            // 目标: 每秒放置 sprayRate 个dab, deltaTime越大放越多
            float dt = ImGui::GetIO().DeltaTime;
            float sprayRate = 30.0f; // 每秒30个dab (约0.5秒填满一个区域)
            accumDabs += dt * sprayRate;
            int numDabs = (int)accumDabs;
            accumDabs -= numDabs;
            for (int i = 0; i < numDabs && i < 10; i++) { // 每帧最多10个dab防止极端情况
                dabX.push_back(cx);
                dabY.push_back(cy);
            }
            remDist = 0.f;
        } else if (shape == 2) {
            // (#2878/#14519) 矢量渲染(idleAccum=false)喷枪零长段=重复控制点
            // 的叠加单元: 每次放1 dab(ADD累积) — 笔迹输入的定时控制点(30/s)
            // 经此处转为与像素模式静止累积同浓度增速
            dabX.push_back(cx);
            dabY.push_back(cy);
        } else {
            // 其他形状/粉笔: 静止时仅初始dab (帧率独立, 不累积)
            if (remDist < -0.5f) {
                // 已画过初始dab
            } else {
                dabX.push_back(cx);
                dabY.push_back(cy);
                remDist = -1.f;
            }
        }
    } else {
        // 沿路径放置dab, 考虑跨帧残留距离
        // 如果remDist为负(初始dab标记), 重置为0开始正常间距
        if (remDist < 0.f) remDist = 0.f;
        float nx = dx / segLen, ny = dy / segLen;
        float dist = remDist;
        while (dist <= segLen) {
            dabX.push_back(lx + nx * dist);
            dabY.push_back(ly + ny * dist);
            dist += spacing;
        }
        remDist = dist - segLen;
        // 确保至少有一个dab
        if (dabX.empty()) {
            dabX.push_back(cx);
            dabY.push_back(cy);
            remDist = 0.f;
        }
    }
}
// 像素笔迹入口: 全局间距状态(跨帧/跨层一致)
static void strokeComputeDabs(float lx, float ly, float cx, float cy,
                              float radius, int shape, float opacity, float flow,
                              std::vector<float>& dabX, std::vector<float>& dabY,
                              float& dabOpacity) {
    dabX.clear(); dabY.clear();
    strokeComputeDabsImpl(lx, ly, cx, cy, radius, shape, opacity, flow,
                          true, s_remDist, s_accumDabs, dabX, dabY, dabOpacity);
}
// (#14072-1) 导出核心: 状态注入(矢量边线渲染用局部状态, 不污染进行中笔迹)
void strokeComputeDabsCore(float lx, float ly, float cx, float cy, float radius,
                           int shape, float opacity, float flow, bool idleAccum,
                           StrokeDabState* stLocal,
                           std::vector<float>& dabX, std::vector<float>& dabY,
                           float& dabOpacity, float spacingOverride) {
    if (stLocal) {
        strokeComputeDabsImpl(lx, ly, cx, cy, radius, shape, opacity, flow,
                              idleAccum, stLocal->remDist, stLocal->accumDabs,
                              dabX, dabY, dabOpacity, spacingOverride);
    } else {
        strokeComputeDabsImpl(lx, ly, cx, cy, radius, shape, opacity, flow,
                              true, s_remDist, s_accumDabs, dabX, dabY, dabOpacity,
                              spacingOverride);
    }
}

// 将dab序列绘制到单图层GPU纹理 (普通层paint/erase, mask层纯A操作)
// dab坐标为画布空间, 按图层变换(offset/rotation/scale)转换到图层本地空间
static void paintDabsToLayer(Layer* l, const std::vector<float>& dabX,
                             const std::vector<float>& dabY,
                             float radius, float hardness, float dabOpacity,
                             const uint8_t color[4], bool eraser, int shape,
                             render::TexHandle selTex,
                             bool det = false, float seed = -1.f) {
    if (!l || !render::g_backend || l->w <= 0 || l->h <= 0 || dabX.empty()) return;
    // (#2750-4) 蒙版图层=完整RGBA像素: 画笔/橡皮与普通图层完全同路径
    // (画笔写RGB+A, 橡皮减A=减强度); 仅线框图层走eraseMask蒙版纹理路径
    bool isMask = l->isCurveLayer;
    // 确保图层纹理存在(首次绘制时创建)
    render::TexHandle tex = isMask ? (render::TexHandle)l->maskTexHandle : (render::TexHandle)l->texHandle;
    if (!tex) {
        if (isMask) { l->uploadMaskTexture(); }
        else { l->uploadTexture(); }
        tex = isMask ? (render::TexHandle)l->maskTexHandle : (render::TexHandle)l->texHandle;
        if (!tex) return;
    }
    // 画布空间dab → 图层本地空间(变换图层正确落笔; 对齐图层=直接平移)
    std::vector<float> lx(dabX.size()), ly(dabY.size());
    for (size_t i = 0; i < dabX.size(); i++)
        canvasToLayerLocal(l, dabX[i], dabY[i], lx[i], ly[i]);
    // 笔刷半径: 面积守恒缩放(视觉大小≈画布空间笔刷大小)
    float sx = std::max(std::abs(l->scaleX), 0.001f);
    float sy = std::max(std::abs(l->scaleY), 0.001f);
    float lr = radius / std::sqrt(sx * sy);
    // GPU: 进入RT → 绘制所有dab → 退出RT
    render::g_backend->beginPaintTarget(tex);
    float r = color[0] / 255.f, g = color[1] / 255.f, b = color[2] / 255.f;
    // 对线框图层: 用paint模式(0)在mask上画擦除强度
    // 对普通/蒙版图层: 画笔用paint(0), 橡皮用erase(1)
    int blendMode = isMask ? 0 : (eraser ? 1 : 0);
    // 颜色通道过滤: 只写勾选通道(RenderTargetWriteMask)
    // 线框图层是纯A操作(擦除强度): 只响应A通道勾选, 不做亮度转换(RGB勾选对mask无意义)
    int cmask = editorCtx().channelMask();
    if (isMask) cmask = (cmask & 8) ? 0xF : 0;
    render::g_backend->paintDabs(lx.data(), ly.data(), (int)lx.size(),
                                 lr, hardness, dabOpacity,
                                 r, g, b, blendMode, l->w, l->h, selTex, shape,
                                 cmask, det, shape == 3 ? seed : -1.f);
    render::g_backend->endPaintTarget();
    if (isMask) l->maskTexDirty = false;
    else {
        l->texDirty = false;
        // (#2750-5) 蒙版层内容(GPU纹理)变化 → 调色范围消费方实时重渲信号
        if (l->isMaskLayer) ++l->maskRev;
    }
}

// 多图层GPU绘制一段笔迹(需求#2734-4/5): 同一dab序列绘制到所有目标图层
// dab间距状态(s_remDist/s_accumDabs)只推进一次, 各层笔迹完全一致
// (#2878) det/seed: 确定性种子(变换层重放=与统一链绘画中同图案)
static void gpuPaintSegmentMulti(const std::vector<Layer*>& targets, float lx, float ly,
                                 float cx, float cy, float radius, float hardness,
                                 float opacity, const uint8_t color[4], bool eraser,
                                 float flow, int shape,
                                 render::TexHandle selTex = render::INVALID_TEX,
                                 bool det = false, float seed = -1.f) {
    if (targets.empty() || !render::g_backend) return;
    std::vector<float> dabX, dabY;
    float dabOpacity = 1.f;
    strokeComputeDabs(lx, ly, cx, cy, radius, shape, opacity, flow, dabX, dabY, dabOpacity);
    for (Layer* l : targets)
        paintDabsToLayer(l, dabX, dabY, radius, hardness, dabOpacity, color, eraser, shape, selTex, det, seed);
    // (#2678保留模式) 本段dab改动的画布区域 → 场景纹理脏矩形(scissor重画)
    // 仅覆盖线段包围盒+半径, 不触发全屏重画 — 画笔光标/笔迹实时跟手的关键
    {
        auto& sctx = editorCtx();
        float minX = std::min(lx, cx) - radius, minY = std::min(ly, cy) - radius;
        float maxX = std::max(lx, cx) + radius, maxY = std::max(ly, cy) + radius;
        sctx.markSceneDirtyCanvasRect((int)std::floor(minX), (int)std::floor(minY),
                                      (int)std::ceil(maxX), (int)std::ceil(maxY));
    }
}

// 单图层GPU绘制(RPC显式layerIdx路径)
static void gpuPaintSegment(Layer* l, float lx, float ly, float cx, float cy,
                            float radius, float hardness, float opacity,
                            const uint8_t color[4], bool eraser, float flow,
                            int shape,
                            render::TexHandle selTex = render::INVALID_TEX) {
    if (!l) return;
    gpuPaintSegmentMulti({ l }, lx, ly, cx, cy, radius, hardness, opacity, color,
                         eraser, flow, shape, selTex);
}

// GPU画笔: 笔画结束 — 异步回读GPU数据供撤销/保存 (鼠标释放时发起)
// (#2678) 旧版主线程同步readbackTexture: 大笔画bbox≈全画布(131MB)在
// UHD620上Map阻塞1s+ = 释放瞬间光标冻死。新版beginAsyncReadback零阻塞,
// editorPollPendingStrokes在完成帧应用像素并pushHistorySnapshot(undo快照
// 需pixels已同步→延迟1~2帧, FIFO顺序保持)。
// 优化: 只回读dab包围盒区域而非全画布
struct PendingStroke {
    render::Backend::AsyncReadback* rb = nullptr;
    Layer* layer = nullptr;        // 主线程唯一访问
    bool isMask = false;
    int x0 = 0, y0 = 0, rw = 0, rh = 0;
    uint64_t group = 0;            // 笔迹组: 多图层一笔共享, 组清空时统一pushHistory
};
static std::vector<PendingStroke> s_pendingStrokes;

// (#2735任务4) 像素变形会话结束: merge=true(松开Ctrl正常结束)先单次合并
// (mode1: 旧区清全透明空洞+变形内容落位)写回图层纹理, GPU结果异步回读落地
// pixels(undo/保存), union bbox参照笔画机制; 快照/浮动副本纹理销毁。
// merge=false(undo恢复/编辑器退出): 丢弃会话不写层。
static void curveWarpSessionEnd(bool merge) {
    if (s_warp.active) {
        auto* B = render::g_backend;
        auto& ctx = editorCtx();
        for (size_t t = 0; t < s_warp.targets.size(); t++) {
            Layer* l = s_warp.targets[t];
            if (B && l && l->texHandle != 0 && s_warp.warped && merge &&
                t < s_warp.floatTex.size() &&
                s_warp.floatTex[t] != render::INVALID_TEX &&
                s_warp.dstA.size() >= s_warp.anchorCount * 2 &&
                s_warp.polyNew.size() >= 6) {
                // 合并(mode1): 底=快照裁旧区 面=变形内容 — 单次写图层纹理
                render::Backend::WarpParams wp;
                wp.srcAnchors = s_warp.srcAnchors.data();
                wp.dstAnchors = s_warp.dstA.data();
                wp.polyOld = s_warp.polyOld.data();
                wp.polyNew = s_warp.polyNew.data();
                wp.anchorCount = (int)s_warp.anchorCount;
                wp.polyCount = (int)(s_warp.polyNew.size() / 2);
                wp.feather = s_warp.featherPx;
                wp.useSim = s_warp.useSimFlag;
                wp.simCSx = s_warp.simCSx; wp.simCSy = s_warp.simCSy;
                wp.simCDx = s_warp.simCDx; wp.simCDy = s_warp.simCDy;
                wp.simK = s_warp.simK; wp.simCosA = s_warp.simC; wp.simSinA = s_warp.simS;
                memcpy(wp.l2c, s_warp.l2c[t].data(), sizeof(wp.l2c));
                memcpy(wp.c2l, s_warp.c2l[t].data(), sizeof(wp.c2l));
                wp.texW = l->w; wp.texH = l->h; wp.mode = 1;
                // scissor=会话union bbox(旧区∪落位区)→图层本地
                int x0=s_warp.bx0, y0=s_warp.by0, x1=s_warp.bx1, y1=s_warp.by1;
                if (x1 < x0 || y1 < y0) { x0=0; y0=0; x1=ctx.canvasW-1; y1=ctx.canvasH-1; }
                float fx0,fy0,fx1,fy1;
                canvasToLayerLocal(l,(float)x0,(float)y0,fx0,fy0);
                canvasToLayerLocal(l,(float)x1,(float)y1,fx1,fy1);
                wp.sx=(int)std::floor(std::min(fx0,fx1))-1;
                wp.sy=(int)std::floor(std::min(fy0,fy1))-1;
                wp.sw=(int)std::ceil(std::max(fx0,fx1))-wp.sx+2;
                wp.sh=(int)std::ceil(std::max(fy0,fy1))-wp.sy+2;
                if (B->paintWarp((render::TexHandle)l->texHandle,
                                 s_warp.snapTex[t], wp)) {
                    l->texDirty = false;   // GPU纹理=权威内容
                    ctx.markSceneDirtyCanvasRect(x0, y0, x1, y1);
                }
            }
            if (B && l && l->texHandle != 0) {
                int x0=s_warp.bx0, y0=s_warp.by0, x1=s_warp.bx1, y1=s_warp.by1;
                if (x1 < x0 || y1 < y0) { x0=0; y0=0; x1=l->w-1; y1=l->h-1; }
                float lx0,ly0,lx1,ly1;
                canvasToLayerLocal(l,(float)x0,(float)y0,lx0,ly0);
                canvasToLayerLocal(l,(float)x1,(float)y1,lx1,ly1);
                int rx0=std::max(0,(int)std::floor(std::min(lx0,lx1)));
                int ry0=std::max(0,(int)std::floor(std::min(ly0,ly1)));
                int rx1=std::min(l->w-1,(int)std::ceil(std::max(lx0,lx1)));
                int ry1=std::min(l->h-1,(int)std::ceil(std::max(ly0,ly1)));
                if (rx0<=rx1 && ry0<=ry1) {
                    int rw=rx1-rx0+1, rh=ry1-ry0+1;
                    auto* rb = B->beginAsyncReadback(
                        (render::TexHandle)l->texHandle, rx0, ry0, rw, rh);
                    if (rb) {
                        PendingStroke ps;
                        ps.rb = rb; ps.layer = l; ps.isMask = false;
                        ps.x0 = rx0; ps.y0 = ry0; ps.rw = rw; ps.rh = rh;
                        ps.group = 0;
                        s_pendingStrokes.push_back(std::move(ps));
                    } else {
                        // 异步API不可用: 同步回读兜底(正确性保底, 低频单次)
                        static thread_local std::vector<uint8_t> tmp;
                        tmp.resize((size_t)rw*rh*4);
                        B->readbackTexture((render::TexHandle)l->texHandle,
                                           tmp.data(), rx0, ry0, rw, rh);
                        if (l->pixels.size() >= (size_t)l->w*l->h*4) {
                            for (int y = 0; y < rh; y++)
                                memcpy(l->pixels.data()+((size_t)(ry0+y)*l->w+rx0)*4,
                                       tmp.data()+(size_t)y*rw*4, (size_t)rw*4);
                            l->texDirty = false;
                            l->markChangeRect(rx0, ry0, rx1, ry1);
                            l->invalidateDirtyRect();
                        }
                    }
                }
            }
            if (B) {
                if (s_warp.snapTex[t] != render::INVALID_TEX)
                    B->destroyTexture(s_warp.snapTex[t]);
                if (t < s_warp.floatTex.size() &&
                    s_warp.floatTex[t] != render::INVALID_TEX)
                    B->destroyTexture(s_warp.floatTex[t]);
            }
        }
    }
    s_warp.active = false;
    s_warp.curveLayer = nullptr;
    s_warp.curveIdx = -1;
    s_warp.anchorCount = 0;
    s_warp.srcAnchors.clear();
    s_warp.polyOld.clear();
    s_warp.targets.clear();
    s_warp.snapTex.clear();
    s_warp.floatTex.clear();
    s_warp.l2c.clear();
    s_warp.c2l.clear();
    s_warp.bx0 = 0; s_warp.by0 = 0; s_warp.bx1 = -1; s_warp.by1 = -1;
    s_warp.warped = false;
    s_warp.dstA.clear();
    s_warp.polyNew.clear();
    s_warp.fbx0 = 0; s_warp.fby0 = 0; s_warp.fbx1 = -1; s_warp.fby1 = -1;
}

// 组完成判定: 该组在队列中已无残留(全部落地/丢弃)时返回true
static bool strokeGroupDrained(uint64_t group) {
    for (auto& s : s_pendingStrokes) if (s.group == group) return false;
    return true;
}

static void gpuPaintEnd(Layer* l, bool eraser, uint64_t group = 0) {
    if (!l || !render::g_backend || l->w <= 0 || l->h <= 0) return;
    // (#2750-4) 蒙版层与普通层同路径回读pixels; 仅线框层走eraseMask
    bool isMask = l->isCurveLayer;
    render::TexHandle tex = isMask ? (render::TexHandle)l->maskTexHandle : (render::TexHandle)l->texHandle;
    if (!tex) return;
    // 回读区域 = 本笔画dab包围盒(画布空间→图层本地空间, clamp到层边界); 无效则全量回退
    int x0=0, y0=0, x1=l->w-1, y1=l->h-1;
    if (s_strokeBoundsValid) {
        // bbox四角变换到图层空间取保守包围盒(变换图层正确回读区域)
        float corners[4][2] = {{s_strokeMinX,s_strokeMinY},{s_strokeMaxX,s_strokeMinY},
                               {s_strokeMaxX,s_strokeMaxY},{s_strokeMinX,s_strokeMaxY}};
        float sx=std::max(std::abs(l->scaleX),0.001f), sy=std::max(std::abs(l->scaleY),0.001f);
        float pad=s_strokeRadius/std::sqrt(sx*sy)+2.f;   // 半径扩张(面积守恒缩放+余量)
        float lminX=1e30f,lminY=1e30f,lmaxX=-1e30f,lmaxY=-1e30f;
        for(auto&c:corners){
            float px,py;canvasToLayerLocal(l,c[0],c[1],px,py);
            lminX=std::min(lminX,px);lmaxX=std::max(lmaxX,px);
            lminY=std::min(lminY,py);lmaxY=std::max(lmaxY,py);
        }
        int bx0=(int)std::floor(lminX-pad), by0=(int)std::floor(lminY-pad);
        int bx1=(int)std::ceil(lmaxX+pad), by1=(int)std::ceil(lmaxY+pad);
        bx0=std::max(0,std::min(bx0,l->w-1)); by0=std::max(0,std::min(by0,l->h-1));
        bx1=std::max(0,std::min(bx1,l->w-1)); by1=std::max(0,std::min(by1,l->h-1));
        if (bx0<=bx1 && by0<=by1) { x0=bx0; y0=by0; x1=bx1; y1=by1; }
    }
    int rw = x1-x0+1, rh = y1-y0+1;
    if (rw <= 0 || rh <= 0) return;
    auto* rb = render::g_backend->beginAsyncReadback(tex, x0, y0, rw, rh);
    if (rb) {
        PendingStroke ps;
        ps.rb = rb; ps.layer = l; ps.isMask = isMask;
        ps.x0 = x0; ps.y0 = y0; ps.rw = rw; ps.rh = rh;
        ps.group = group;
        s_pendingStrokes.push_back(std::move(ps));
        return;
    }
    // API不可用(罕见): 同步回退(旧路径, 正确性保底)
    static thread_local std::vector<uint8_t> tmp;
    tmp.resize((size_t)rw * rh * 4);
    render::g_backend->readbackTexture(tex, tmp.data(), x0, y0, rw, rh);
    if (isMask) {
        if (l->eraseMask.size() != (size_t)l->w * l->h) l->initEraseMask();
        for (int y = 0; y < rh; y++) {
            const uint8_t* src = tmp.data() + (size_t)y*rw*4 + 3;
            uint8_t* dst = l->eraseMask.data() + (size_t)(y0+y)*l->w + x0;
            for (int x = 0; x < rw; x++) dst[x] = src[x*4];
        }
        l->maskTexDirty = false;
        l->markChangeRect(x0, y0, x1, y1); // undo增量: 笔画实际区域
        l->invalidateMaskDirtyRect();
    } else {
        for (int y = 0; y < rh; y++) {
            memcpy(l->pixels.data() + ((size_t)(y0+y)*l->w + x0)*4,
                   tmp.data() + (size_t)y*rw*4, (size_t)rw*4);
        }
        l->texDirty = false;
        l->markChangeRect(x0, y0, x1, y1); // undo增量: 笔画实际区域
        l->invalidateDirtyRect();
    }
}
// (#14080/#2878统一链) 像素笔迹收尾: 承载层vectorTex内容(=实时渲染全量
// 内容, editorRenderLiveGrp直渲)合并回各原始目标层后弃层。对齐层=
// compositeTexPass直传GPU内容1:1精确; 变换层=vectorEdgeDabBatches(与
// 实时渲染同一条采样/放置/调制链)+paintDabsToLayer(canvasToLayerLocal
// 层变换落笔, det=true种子确定性=与绘画中同图案)。pxGrps/pxLiveSt承载
// 渲染输入, sl->curveAnchors=最终渲染锚点(editorRenderLiveGrp已填)。
static void editorFinishPixelStroke(){
    auto&ctx=editorCtx();
    Layer* sl=s_paint.strokeLayer;
    if(!sl){s_paint.origTargets.clear();s_paint.pxGrps.clear();return;}
    s_paint.strokeLayer=nullptr;
    auto* B=render::g_backend;
    render::TexHandle srcTex=sl->vectorTexHandle?(render::TexHandle)sl->vectorTexHandle
                                                 :render::INVALID_TEX;
    for(Layer* tl:s_paint.origTargets){
        if(!tl)continue;
        bool aligned=tl->w==ctx.canvasW&&tl->h==ctx.canvasH&&
                     std::abs(tl->effOffX())<0.01f&&std::abs(tl->effOffY())<0.01f&&   // (#3046) 有效偏移
                     std::abs(tl->rotation)<0.01f&&
                     std::abs(tl->scaleX-1.f)<0.001f&&std::abs(tl->scaleY-1.f)<0.001f;
        render::TexHandle dst=tl->isCurveLayer?(render::TexHandle)tl->maskTexHandle
                                               :(render::TexHandle)tl->texHandle;
        if(B&&srcTex!=render::INVALID_TEX&&aligned&&dst){
            // (#14080) 对齐层: 承载层(straight-alpha)over合成进目标层
            B->compositeTexPass(dst,srcTex,s_paint.clipTex,0,0,0xF);
        }else{
            // (#2878) 变换层兜底: 统一链桶批次dab烧录(sl->curveAnchors=实时
            // 渲染锚点+pxLiveSt=实时样式 → 与绘画中vectorTex内容同图案)
            static std::vector<editor::EdgeDabBatch> batches;
            float chalkSeed=-1.f;
            if(!sl->curveAnchors.empty()&&
               editor::vectorEdgeDabBatches(sl->curveAnchors[0],true,s_paint.pxLiveSt,
                                            ctx.canvasW,ctx.canvasH,batches,chalkSeed)){
                for(const auto&b:batches)
                    if(!b.x.empty())
                        paintDabsToLayer(tl,b.x,b.y,b.radius,s_paint.pxLiveSt.hardness,
                                         b.opacity,s_paint.pxLiveSt.color,false,
                                         (int)s_paint.pxLiveSt.shape,s_paint.clipTex,
                                         true,chalkSeed);
            }
        }
        // GPU内容→CPU pixels异步回读(undo/保存), 组内统一历史
        gpuPaintEnd(tl,s_paint.gpuErase,s_paint.group);
    }
    // 弃承载层(像素仅预览, 已合并; 无回读无历史): 释放vectorTex(RT)防泄漏
    sl->vectorStrokeLive=false;
    releaseLayerVectorTexture(*sl);
    for(size_t i=0;i<ctx.layers.size();i++){
        if(ctx.layers[i].get()==sl){ctx.deleteLayer((int)i);break;}
    }
    // (#2830) 恢复承载层创建前的选中态(addLayerAt副作用: 改active+清多选;
    // 建+删对层栈是恒等变换, 旧索引直接有效)
    if(s_paint.preCarrierActive>=0&&
       s_paint.preCarrierActive<(int)ctx.layers.size()){
        ctx.activeLayerIdx=s_paint.preCarrierActive;
        ctx.multiSelectIndices=s_paint.preCarrierSel;
        ctx.sanitizeSelection();
    }
    s_paint.preCarrierActive=-1; s_paint.preCarrierSel.clear();
    s_paint.origTargets.clear();
    s_paint.pxGrps.clear();
    ctx.markDirty();
}

// 异步笔画像素落地(主线程): 回读完成帧调用
static void applyPendingStrokePixels(PendingStroke& ps, const uint8_t* ptr, int pitch) {
    Layer* l = ps.layer;
    if (!l || !ptr) return;
    if (ps.isMask) {
        if (l->eraseMask.size() != (size_t)l->w * l->h) l->initEraseMask();
        for (int y = 0; y < ps.rh; y++) {
            const uint8_t* src = ptr + (size_t)y*pitch + 3;
            uint8_t* dst = l->eraseMask.data() + (size_t)(ps.y0+y)*l->w + ps.x0;
            for (int x = 0; x < ps.rw; x++) dst[x] = src[x*4];
        }
        l->maskTexDirty = false;
        l->markChangeRect(ps.x0, ps.y0, ps.x0+ps.rw-1, ps.y0+ps.rh-1);
        l->invalidateMaskDirtyRect();
    } else {
        if (l->pixels.size() < (size_t)l->w*l->h*4) return;
        for (int y = 0; y < ps.rh; y++) {
            memcpy(l->pixels.data() + ((size_t)(ps.y0+y)*l->w + ps.x0)*4,
                   ptr + (size_t)y*pitch, (size_t)ps.rw*4);
        }
        l->texDirty = false;
        l->markChangeRect(ps.x0, ps.y0, ps.x0+ps.rw-1, ps.y0+ps.rh-1);
        l->invalidateDirtyRect();
    }
}

// (#2678) 回读落地前图层可能已被结构操作(合并/删除/undo恢复)销毁 — 悬垂防护:
// 仅当指针仍被ctx.layers持有才应用像素(否则丢弃该笔迹的CPU落地, GPU资源照常释放)
static bool strokeLayerAlive(const Layer* l) {
    if (!l) return false;
    for (auto& lyr : editorCtx().layers)
        if (lyr.get() == l) return true;
    return false;
}

// 每帧推进笔画回读(editorPollAsyncOps调用): FIFO完成→应用像素→延迟push
// 多图层一笔=N条同组PendingStroke: 组清空后统一push一次(单笔单undo)
void editorPollPendingStrokes() {
    auto* B = render::g_backend;
    if (!B) return;
    uint64_t doneGroups[16]; int nDone = 0;
    for (auto it = s_pendingStrokes.begin(); it != s_pendingStrokes.end();) {
        const uint8_t* ptr = nullptr; int pitch = 0;
        if (!B->pollAsyncReadback(it->rb, ptr, pitch)) { ++it; continue; }
        PendingStroke ps = std::move(*it);
        it = s_pendingStrokes.erase(it);
        bool alive = strokeLayerAlive(ps.layer);
        if (ptr && alive) applyPendingStrokePixels(ps, ptr, pitch);
        B->endAsyncReadback(ps.rb);
        if (alive) {   // undo快照延迟到此(pixels已同步); Core版防递归
            bool known = false;
            for (int k = 0; k < nDone; k++) if (doneGroups[k] == ps.group) { known = true; break; }
            if (!known && nDone < 16) doneGroups[nDone++] = ps.group;
        }
    }
    // 组内全部落地(队列无残留)才push, 保证多图层一笔一次undo
    for (int k = 0; k < nDone; k++)
        if (strokeGroupDrained(doneGroups[k])) pushHistorySnapshotCore();
}

// 阻塞冲刷在飞笔画回读 — undo/redo/保存/退出编辑器前调用(modal前置, ≤1次GPU拷贝时长)
void editorFlushPendingStrokeReadbacks() {
    auto* B = render::g_backend;
    uint64_t doneGroups[16]; int nDone = 0;
    while (!s_pendingStrokes.empty() && B) {
        const uint8_t* ptr = nullptr; int pitch = 0;
        if (!B->pollAsyncReadback(s_pendingStrokes[0].rb, ptr, pitch)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        PendingStroke ps = std::move(s_pendingStrokes[0]);
        s_pendingStrokes.erase(s_pendingStrokes.begin());
        bool alive = strokeLayerAlive(ps.layer);
        if (ptr && alive) applyPendingStrokePixels(ps, ptr, pitch);
        B->endAsyncReadback(ps.rb);
        if (alive) {   // Core版: 此处已在flush内, 防递归
            bool known = false;
            for (int k = 0; k < nDone; k++) if (doneGroups[k] == ps.group) { known = true; break; }
            if (!known && nDone < 16) doneGroups[nDone++] = ps.group;
        }
    }
    for (int k = 0; k < nDone; k++)
        if (strokeGroupDrained(doneGroups[k])) pushHistorySnapshotCore();
}
// (#2678) GPU渐变: 单quad全图层per-pixel着色(线性/径向/角度), CPU零逐像素
// 循环(旧版4K全图CPU循环+atan2=超大图秒级延迟)。像素/undo走异步回读落地
// (与笔画同一PendingStroke机制: 完成帧apply+pushHistorySnapshotCore)。
// 返回false=GPU路径不可用(着色器未就绪/无后端), 调用方回退CPU drawGradient。
static bool gpuGradient(Layer* l, float x0, float y0, float x1, float y1,
                        const uint8_t c1[4], const uint8_t c2[4], int type,
                        render::TexHandle selTex = render::INVALID_TEX, uint64_t group = 0) {
    if (!l || !render::g_backend || l->w <= 0 || l->h <= 0) return false;
    if (l->isCurveLayer) return false;   // 线框层语义走CPU (#2750: 蒙版层=像素同GPU路径)
    render::TexHandle tex = (render::TexHandle)l->texHandle;
    if (!tex) {
        l->uploadTexture();
        tex = (render::TexHandle)l->texHandle;
        if (!tex) return false;
    }
    if (!render::g_backend->beginPaintTarget(tex)) return false;
    bool ok = render::g_backend->paintGradient(
        x0, y0, x1, y1,
        c1[0]/255.f, c1[1]/255.f, c1[2]/255.f, c1[3]/255.f,
        c2[0]/255.f, c2[1]/255.f, c2[2]/255.f, c2[3]/255.f,
        type, l->w, l->h,
        selTex != render::INVALID_TEX ? selTex : getSelectionTexture(),
        editorCtx().channelMask());
    render::g_backend->endPaintTarget();
    if (!ok) return false;
    l->texDirty = false;                    // GPU纹理已是最新
    editorCtx().markSceneDirtyFull();       // 内容全变 → 场景全量重画上屏
    // 像素落地: 异步回读全图层(完成帧apply+markChangeRect全图+快照)
    auto* rb = render::g_backend->beginAsyncReadback(tex, 0, 0, l->w, l->h);
    if (rb) {
        PendingStroke ps;
        ps.rb = rb; ps.layer = l; ps.isMask = false;
        ps.x0 = 0; ps.y0 = 0; ps.rw = l->w; ps.rh = l->h;
        ps.group = group;
        s_pendingStrokes.push_back(std::move(ps));
        return true;
    }
    // 回读API不可用(罕见): 同步回退保数据(旧路径正确性保底)
    static std::vector<uint8_t> gtmp;
    gtmp.resize((size_t)l->w * l->h * 4);
    render::g_backend->readbackTexture(tex, gtmp.data(), 0, 0, l->w, l->h);
    if (l->pixels.size() >= (size_t)l->w * l->h * 4)
        memcpy(l->pixels.data(), gtmp.data(), (size_t)l->w * l->h * 4);
    l->texDirty = false;
    l->markFullChange();
    l->invalidateDirtyRect();
    return true;
}

struct SelState{bool sel=false;float sx=0,sy=0,cx=0,cy=0;std::vector<float> lasso;};
static SelState s_sel;
struct GradState{bool drag=false;float sx=0,sy=0;};
static GradState s_grad;
struct TextState{bool placing=true;}; // 默认就是放置模式
static TextState s_text;
static ClipboardData s_clip;
bool s_showSaveDialog=false; // 退出时保存确认对话框 (extern in editor_ui.h)
// 退出保存状态机: 0=未激活(对话框正常显示) 1=保存中(等异步完成)
// 保存完成→exitEditor; 保存中按"取消"=取消退出(不取消保存)留在编辑模式
static int s_exitSaveState = 0;
static bool s_saveFailToast = false;      // 保存失败提示(退出流程中)
static float s_saveFailToastTimer = 0.f;
// 画布应用pending (#2531): GPU重采样shader后台编译期间挂起参数,
// 面板每帧重试, 编译完成自动应用(通常1-2帧)
struct CanvasApplyPending {
    bool valid=false;
    int nw=0,nh=0;
    bool scale=false;
    int ac=1,ar=1;
};
static CanvasApplyPending s_canvasApplyPending;

// ============================================================================
// 工具面板保存路径访问 + 退出时目标文件变化检测
// ============================================================================
std::string editorPanelSavePath() {
    return s_saveAsPath;   // 工具面板当前保存路径(空=未设置, 调用方回退sourceImagePath)
}

// 目标文件基线状态(进入编辑器/保存成功后记录, 退出时比对)
struct TargetFileBaseline {
    bool valid = false;
    bool existed = false;
    uintmax_t size = 0;
    int64_t mtimeMs = 0;
};
static TargetFileBaseline s_targetBaseline;

// 读取文件状态(存在性/大小/mtime毫秒); 返回false=文件不存在或不可访问
static bool readTargetFileState(const std::string& path, uintmax_t& outSize, int64_t& outMtimeMs) {
    std::error_code ec;
    fs::path fp = fs::u8path(path);
    if (!fs::exists(fp, ec) || ec) return false;
    auto st = fs::status(fp, ec);
    if (ec || st.type() != fs::file_type::regular) return false;
    auto lm = fs::last_write_time(fp, ec);
    if (ec) return false;
    // mtime仅用于比对变化, 无需换算Unix epoch — file_clock原始计数即可
    outMtimeMs = lm.time_since_epoch().count();
    outSize = fs::file_size(fp, ec);
    if (ec) return false;
    return true;
}

// 刷新基线(enterEditor加载完成/每次保存成功后调用)
static void refreshTargetBaseline(const std::string& path) {
    s_targetBaseline = TargetFileBaseline{};
    if (path.empty()) return;
    uintmax_t sz = 0; int64_t mt = 0;
    s_targetBaseline.existed = readTargetFileState(path, sz, mt);
    s_targetBaseline.size = sz;
    s_targetBaseline.mtimeMs = mt;
    s_targetBaseline.valid = true;
}

// 公共导出 — 保存成功后外部(editor.cpp)请求基线刷新
// (退出检测在editor.cpp, 保存成功瞬间即刷基线, 不依赖UI通知帧时序)
void editorRequestBaselineRefresh(const std::string& path) {
    refreshTargetBaseline(path);
}

// 异步保存进行中请求退出 → 进入"正在保存"等待对话框(s_exitSaveState=1)
// 由requestExitEditor在editorIsSaving()时调用, 复用退出保存状态机:
// 进度条+取消按钮, 保存成功自动exitEditor/失败留在编辑模式(不丢未保存修改)
void editorBeginExitWaitSave() {
    s_showSaveDialog = true;   // 显示对话框(等待态只渲染进度+取消)
    s_exitSaveState = 1;       // 进入"等待保存完成"状态
}

// 保存确认框已弹出时, Esc等效"取消"按钮: 关闭对话框留在编辑模式
// (等待态同"取消": 取消退出, 异步保存转后台继续, 修改不丢失)
void editorCancelExitSaveDialog() {
    if (!s_showSaveDialog) return;
    s_exitSaveState = 0;
    s_showSaveDialog = false;
}

bool editorTargetFileChanged() {
    if (!s_targetBaseline.valid) return false;     // 无基线(未加载完成)=不拦截
    // 检测路径以工具面板路径为准, 为空则默认原始文件路径
    std::string target = editorPanelSavePath();
    if (target.empty()) target = editorCtx().sourceImagePath;
    if (target.empty()) return false;
    // 保存成功后立刻退出(通知帧未跑) — 基线仍指向旧状态会被误判"外部改变";
    // 检测到新成功保存(successCount变化)→当场刷新基线→视为一致
    static unsigned long long s_lastSeenSaveCount = 0;
    unsigned long long saveCnt = editorSaveSuccessCount();
    if (saveCnt != s_lastSeenSaveCount) {
        s_lastSeenSaveCount = saveCnt;
        refreshTargetBaseline(target);
        return false;
    }
    uintmax_t sz = 0; int64_t mt = 0;
    bool exists = readTargetFileState(target, sz, mt);
    if (!s_targetBaseline.existed) return exists;  // 基线不存在→现在存在=被外部创建
    if (!exists) return true;                      // 基线存在→现在不存在=被外部删除
    return sz != s_targetBaseline.size || mt != s_targetBaseline.mtimeMs; // 大小/mtime变化
}

// ── AV1扩展安装提示窗口(保存fcp时检测触发) ──
static bool s_av1ExtPromptOpen = false;
static bool s_av1ExtInstalling = false;   // winget安装中
static float s_av1ExtInstallTimer = 0.f;  // 安装等待计时(到时提示重启生效)
static bool s_av1ExtInstallDone = false;  // 安装命令已返回
// 触发: 保存fcp成功后检测"硬件支持但扩展未装"且未"不再提示"
static void checkAv1ExtPromptAfterFcpSave() {
    if (s_av1ExtPromptOpen || g_config.av1ExtPromptDismissed) return;
    if (avifc::hwAv1ExtMissing()) {
        s_av1ExtPromptOpen = true;
        dbgPrint("[editor] AV1扩展提示: GPU有AV1能力但AV1 Video Extension未装"
                 "(硬解未激活), 建议安装\n");
    }
}
// "帮我安装": winget静默安装微软AV1 Video Extension(Store包9MVZQVXJBQ9V)
static void av1ExtStartInstall() {
    if (s_av1ExtInstalling) return;
    s_av1ExtInstalling = true;
    s_av1ExtInstallDone = false;
    s_av1ExtInstallTimer = 0.f;
    fcc::threads::spawn("editor/av1-install", [] {
        // 换出msstore源一次(冷缓存慢), 然后安装 — 全静默
        int rc = system("winget install --id 9MVZQVXJBQ9V --source msstore "
                        "--accept-package-agreements --accept-source-agreements "
                        "--silent > NUL 2>&1");
        dbgPrint("[editor] AV1扩展安装命令返回: %d\n", rc);
        s_av1ExtInstallDone = true;
    });   // #3115: 命名注册（退出屏障有界回收，超时detach不卡退出）
}
// 提示窗口渲染(编辑器UI末尾调用)
static void renderAv1ExtPrompt() {
    if (!s_av1ExtPromptOpen) return;
    auto& v = g_viewer;
    // 安装完成计时: 完成后等2s让用户看到结果, 自动关窗
    if (s_av1ExtInstalling && s_av1ExtInstallDone) {
        s_av1ExtInstallTimer += ImGui::GetIO().DeltaTime;
        if (s_av1ExtInstallTimer > 2.f) {
            s_av1ExtPromptOpen = false;
            s_av1ExtInstalling = false;
            g_viewer.showToast(_("AV1扩展安装完成, 重启软件后硬解生效"));
        }
    }
    float winW = 440.f, winH = 210.f;
    ImGui::SetNextWindowPos(ImVec2(v.screenW * 0.5f - winW * 0.5f,
                                   v.screenH * 0.5f - winH * 0.5f),
                            ImGuiCond_Appearing);
    ImGui::SetNextWindowSize(ImVec2(winW, winH), ImGuiCond_Appearing);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize;
    std::string title = _("安装AV1扩展") + std::string("###Av1ExtPrompt");
    if (!ImGui::Begin(title.c_str(), &s_av1ExtPromptOpen, flags))
        { ImGui::End(); return; }
    ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x);
    if (s_av1ExtInstalling) {
        ImGui::TextUnformatted(s_av1ExtInstallDone
            ? _("安装命令已执行, 窗口即将自动关闭…")
            : _("正在通过 winget 安装 AV1 Video Extension…(约10-60秒)"));
    } else {
        ImGui::TextUnformatted(
            _("检测到显卡具备AV1硬件加速能力, 但系统未安装"
              "\"AV1 Video Extension\"组件, AVIF图片/fcp动画的硬件加速解码"
              "尚未激活(当前为软件解码, 动画加载较慢)。\n"
              "安装此微软官方免费组件后即可自动启用硬解, 大幅提速。"));
    }
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 8));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 8));
    float btnH = 32.f;
    float contentW = ImGui::GetContentRegionAvail().x;
    float gap = ImGui::GetStyle().ItemSpacing.x;
    float btnW = (contentW - gap * 2.f) / 3.f;
    if (!s_av1ExtInstalling) {
        if (ImGui::Button(_("帮我安装"), ImVec2(btnW, btnH))) {
            g_config.av1ExtPromptDismissed = true; // 安装过就不再提示
            settingsSave();
            av1ExtStartInstall();
        }
        ImGui::SameLine();
        if (ImGui::Button(_("暂不安装"), ImVec2(btnW, btnH))) {
            s_av1ExtPromptOpen = false; // 下次保存fcp再提示
        }
        ImGui::SameLine();
        if (ImGui::Button(_("不再提示"), ImVec2(btnW, btnH))) {
            g_config.av1ExtPromptDismissed = true;
            settingsSave();
            s_av1ExtPromptOpen = false;
        }
    } else {
        // 安装中: 只留关闭按钮
        if (ImGui::Button(_("关闭"), ImVec2(contentW, btnH)))
            s_av1ExtPromptOpen = false;
    }
    ImGui::End();
}

// ── 面板吸附: 统一吸附管理器 psnap (panel_snap.h, #2603) ──
// snap编码/行为规范见 panel_snap.h; 打开默认吸附侧由 isLeftSide 决定。

struct PanelSnapState {
    psnap::Ctx snap;                        // 统一吸附状态机
    bool valid = false;                     // 本帧面板矩形有效
    bool isLeftSide = true;                 // 记忆默认吸附侧(重开时用)
    // 面板区域 (供hit-test)
    float pos_x = 0, pos_y = 0, w = 0, h = 0;
};
static PanelSnapState s_leftPanel, s_rightPanel;
static struct RightPanelInit{RightPanelInit(){s_rightPanel.isLeftSide=false;}}s_rightInit;
// (#15094-2) 图层面板高度: 用户 grip 拖拽改高后记忆(会话期, 不再跟随图片高度)
static float s_panelUserH=-1.f;       // 用户设定的高度(-1=未设)
static bool  s_panelUserSized=false;  // 已手动调高
// (#15094) 每帧更新的自动化快照(供 editor.info RPC)
static LayerPanelDbg s_panelDbg;
LayerPanelDbg getLayerPanelDbg(){ return s_panelDbg; }

// 公共接口: 获取面板状态
PanelState getLeftPanelState(){PanelState p;p.valid=s_leftPanel.valid;p.pos_x=s_leftPanel.pos_x;p.pos_y=s_leftPanel.pos_y;p.w=s_leftPanel.w;p.h=s_leftPanel.h;p.isLeftSide=s_leftPanel.isLeftSide;return p;}
PanelState getRightPanelState(){PanelState p;p.valid=s_rightPanel.valid;p.pos_x=s_rightPanel.pos_x;p.pos_y=s_rightPanel.pos_y;p.w=s_rightPanel.w;p.h=s_rightPanel.h;p.isLeftSide=s_rightPanel.isLeftSide;return p;}

// 面板不可交换 — 保持相对位置永远不变
static void checkPanelSwap(){}

// 获取图片屏幕矩形 (统一管理器同源)
// ============================================================================
// (#2847风主令·纯GPU软件) 矢量线框层取色 = 异步采样GPU矢量显示RT。
// 协议(与笔画/备份回读同一): beginAsyncReadback 仅记录GPU命令立即返回 →
// 每帧 pollAsyncReadback 非阻塞轮询(完成才Map拷贝) → endAsyncReadback 释放。
// 零同步回读、零CPU光栅化(矢量光栅唯一实现=renderVectorCurvesToRT)。
// ============================================================================
struct VecPickSlot {
    Layer* layer = nullptr;
    int ix = -1, iy = -1;              // 上次请求中心(画布像素)
    uint64_t dispSig = 0;              // 显示RT内容签名(变化即重采样)
    int ox = 0, oy = 0, bw = 0, bh = 0;   // RT texel采样区
    float stepX = 1.f, stepY = 1.f;       // texel/画布像素(=RT尺寸/图层尺寸)
    render::Backend::AsyncReadback* rb = nullptr;
    std::vector<uint8_t> buf;             // RGBA8 bw*bh
    bool valid = false;
};
static VecPickSlot s_vecPick[4];

// 完成帧消费(非阻塞): poll成功→拷入缓存→end释放映射
static void vecPickPollDone() {
    auto* B = render::g_backend;
    if (!B) return;
    for (auto& s : s_vecPick) {
        if (!s.rb) continue;
        const uint8_t* ptr = nullptr; int pitch = 0;
        if (!B->pollAsyncReadback(s.rb, ptr, pitch)) continue;   // 在飞: 零阻塞跳过
        if (ptr && s.bw > 0 && s.bh > 0) {
            s.buf.resize((size_t)s.bw * s.bh * 4);
            for (int y = 0; y < s.bh; y++)
                memcpy(s.buf.data() + (size_t)y * s.bw * 4,
                       ptr + (size_t)y * pitch, (size_t)s.bw * 4);
            s.valid = true;
        } else {
            s.valid = false;
        }
        B->endAsyncReadback(s.rb);
        s.rb = nullptr;
    }
}

// 可见矢量层各请求一次5×5画布邻域异步采样; 位置与RT内容未变则沿用缓存(零GPU流量)
static void vecPickRequest(EditorContext& ctx, int ix, int iy) {
    auto* B = render::g_backend;
    if (!B) return;
    for (auto& l : ctx.layers) {
        if (!l || !l->visible || !l->isCurveLayer || !l->isVectorLayer) continue;
        if (!l->vectorDispTexHandle || l->vectorDispTexW <= 0 || l->vectorDispTexH <= 0) continue;
        VecPickSlot* s = nullptr;
        for (auto& e : s_vecPick) if (e.layer == l.get()) { s = &e; break; }
        if (!s) for (auto& e : s_vecPick) if (!e.rb) { s = &e; break; }   // 空闲槽复用
        if (!s) continue;                                                  // 全在飞: 本帧跳过
        // 显示映射(与矢量层quad显示同数学): RT texel u ↔ 画布x = offX + u*l->w/RTW
        const float stepX = (float)l->vectorDispTexW / (float)(l->w > 0 ? l->w : ctx.canvasW);
        const float stepY = (float)l->vectorDispTexH / (float)(l->h > 0 ? l->h : ctx.canvasH);
        if (s->layer == l.get() && s->ix == ix && s->iy == iy &&
            s->dispSig == l->vectorDispSig && s->valid) continue;   // 无变化=不重复采样
        if (s->rb) { B->endAsyncReadback(s->rb); s->rb = nullptr; }
        int ox = std::max(0, (int)std::floor(((float)ix - 2.f - l->effOffX()) * stepX));   // (#3046) 有效偏移
        int oy = std::max(0, (int)std::floor(((float)iy - 2.f - l->effOffY()) * stepY));
        int bw = std::min((int)std::ceil(5.f * stepX) + 1, l->vectorDispTexW - ox);
        int bh = std::min((int)std::ceil(5.f * stepY) + 1, l->vectorDispTexH - oy);
        if (bw <= 0 || bh <= 0) { s->valid = false; continue; }
        s->layer = l.get(); s->ix = ix; s->iy = iy; s->dispSig = l->vectorDispSig;
        s->ox = ox; s->oy = oy; s->bw = bw; s->bh = bh;
        s->stepX = stepX; s->stepY = stepY;
        s->valid = false;
        s->rb = B->beginAsyncReadback((render::TexHandle)l->vectorDispTexHandle, ox, oy, bw, bh);
    }
}

// 取色: 读槽位缓存最近texel(无同步回读; 数据最多滞后1帧)
static bool vecPickSample(const Layer& l, int px, int py, uint8_t out[4]) {
    for (const auto& s : s_vecPick) {
        if (s.layer != &l || !s.valid || s.buf.empty()) continue;
        const int sx = (int)std::lround(((float)px - l.effOffX()) * s.stepX - (float)s.ox);   // (#3046) 有效偏移
        const int sy = (int)std::lround(((float)py - l.effOffY()) * s.stepY - (float)s.oy);
        if (sx < 0 || sx >= s.bw || sy < 0 || sy >= s.bh) return false;
        memcpy(out, s.buf.data() + ((size_t)sy * s.bw + sx) * 4, 4);
        return true;
    }
    return false;
}

static void getImageRect(float&imgL,float&imgT,float&imgR,float&imgB){
    psnap::imageRect(imgL,imgT,imgR,imgB);
}

// 面板收尾: psnap 状态机推进 + 矩形/默认吸附侧回写 (Begin后调用)
static void finishPanelSnap(PanelSnapState& st){
    psnap::end(st.snap);
    st.pos_x = st.snap.pos.x; st.pos_y = st.snap.pos.y;
    st.w = st.snap.size.x;    st.h = st.snap.size.y;
    st.valid = st.snap.geomValid;
    if(st.snap.snapX==1||st.snap.snapX==3) st.isLeftSide=false;
    else if(st.snap.snapX==2||st.snap.snapX==4) st.isLeftSide=true;
}

// ============================================================================
// 笔迹预览: GPU paintDabs渲染到临时纹理, ImGui::Image显示
// 缓存纹理, 仅参数变化时重新渲染
// ============================================================================
struct BrushPreviewCache {
    render::TexHandle tex = render::INVALID_TEX;
    int w = 0, h = 0;
    // 参数指纹: 检测参数是否变化
    float sz=0, hd=0, op=0, fl=0;
    int sh=-1;
    uint8_t col[4]={0,0,0,0};
    bool valid=false;
};
static BrushPreviewCache s_presetPreviewCache[12]; // 预设画笔图标缓存
// 预设画笔悬浮预览 (文件作用域, 供renderEditorPanels独立窗口使用)
static int s_hoveredPreset = -1;
static bool s_hoveredPresetValid = false;
struct HoverPresetParams{ float sz=0,hd=0,op=0; int sh=0; };
static HoverPresetParams s_hoverPresetParams;
// (#2996风主令) 笔刷形状悬浮: 当前参数只改形状的笔迹预览(与预设画笔同机制)
static int s_hoveredShape = -1;
static HoverPresetParams s_hoverShapeParams;

// (#2996风主令#15220/#15233) 画笔/橡皮"大小"上限: =画布较长边的30%向下取整到整像素
// (严格不超过该比例), 该上限本身最小为100(极小画布保底); 参数范围下限恒为0
static float editorBrushSizeMax(const EditorContext& ctx){
    float dim=(float)(std::max)(1,(std::max)(ctx.canvasW,ctx.canvasH));
    return (std::max)(100.f,(float)std::floor(dim*0.3f));
}

// (#2996风主令) 预定义色板: 每行10个, 3行共30色(全部重新定义)-行0灰阶(黑→白),
// 行1鲜色/行2深色按同列同色相对应; HSV生成
static const int kPalCols=10, kPalRows=3;
static void hsvRgb(float h,float s,float v,uint8_t out[4]){
    float c=v*s, x=c*(1.f-std::fabs(std::fmod(h/60.f,2.f)-1.f)), m=v-c;
    float r=0,g=0,b=0;
    if(h<60){r=c;g=x;} else if(h<120){r=x;g=c;} else if(h<180){g=c;b=x;}
    else if(h<240){g=x;b=c;} else if(h<300){r=x;b=c;} else {r=c;b=x;}
    out[0]=(uint8_t)((r+m)*255.f+0.5f); out[1]=(uint8_t)((g+m)*255.f+0.5f);
    out[2]=(uint8_t)((b+m)*255.f+0.5f); out[3]=255;
}
static void buildEditorPalette(std::vector<uint8_t>& pal){
    pal.assign(kPalCols*kPalRows*4,0);
    for(int c=0;c<kPalCols;c++){
        uint8_t rgba[4];
        uint8_t gr=(uint8_t)std::lround(255.f*c/(float)(kPalCols-1));   // 黑→白灰阶
        rgba[0]=rgba[1]=rgba[2]=gr; rgba[3]=255;
        memcpy(&pal[(0*kPalCols+c)*4],rgba,4);
        float hue=360.f*c/(float)kPalCols;
        hsvRgb(hue,1.0f,1.0f,rgba);   memcpy(&pal[(1*kPalCols+c)*4],rgba,4);   // 鲜色
        hsvRgb(hue,0.85f,0.62f,rgba); memcpy(&pal[(2*kPalCols+c)*4],rgba,4);   // 深色
    }
}
// 喷枪CPU预览用全局seed (已废弃, 预览改用GPU)
uint32_t g_airbrushSeed = 0;

// ============================================================================
// (#2862) 历史画笔: 会话期矢量画笔使用记录 (画笔标签页"笔迹"下方)
// 显示60格 = 第1格当前画笔(实时自动更新, 排最前) + 59条FIFO记录(新的靠前)
// ============================================================================
struct BrushHistEntry { float sz=0,hd=0,op=0; int sh=0; uint8_t col[4]={0,0,0,0}; };
static std::vector<BrushHistEntry> s_brushHist;
static BrushPreviewCache s_histPreviewCache[60];    // 历史画笔图标缓存
static int s_hoveredHist = -1;                      // 悬浮历史按钮索引(-1无, 供独立预览窗)
static BrushHistEntry s_hoverHistEntry;             // 悬浮历史项参数
// 20秒规则: 实际绘画收尾时装载快照; 参数被修改→取消, 稳定超20秒→入队
static struct BrushHistPending {
    bool armed = false;
    double steadySince = 0;
    BrushHistEntry snap;
} s_brushHistPending;

static bool brushHistSame(const BrushHistEntry& a, const BrushHistEntry& b){
    return a.sz==b.sz && a.hd==b.hd && a.op==b.op && a.sh==b.sh && !memcmp(a.col,b.col,4);
}
static BrushHistEntry brushHistFromCtx(const EditorContext& ctx){
    BrushHistEntry e;
    e.sz=ctx.brush.size; e.hd=ctx.brush.hardness; e.op=ctx.brush.opacity;
    e.sh=(int)ctx.brush.shape;
    memcpy(e.col,ctx.brush.color,4);
    return e;
}
// (#14332) 当前编辑图片中所有矢量线框/曲线所用画笔(实时: 每帧重收集)
// — 图层栈顶→底遍历(新画的在上=靠前), 层内曲线按序, 同参数去重
static std::vector<BrushHistEntry> brushHistFromCanvas(const EditorContext& ctx){
    std::vector<BrushHistEntry> out;
    for(int li=(int)ctx.layers.size()-1;li>=0;li--){
        const Layer* l=ctx.layers[li].get();
        if(!l||!l->isCurveLayer||!l->isVectorLayer)continue;
        for(const auto& st : l->curveStyles){
            BrushHistEntry e;
            e.sz=st.size; e.hd=st.hardness; e.op=st.opacity;
            e.sh=st.shape;
            memcpy(e.col,st.color,4);
            bool dup=false;
            for(const auto& x:out)if(brushHistSame(x,e)){dup=true;break;}
            if(!dup)out.push_back(e);
        }
    }
    return out;
}
// FIFO入队(头插=新的靠前), 自动去重: 相同项先移除; 上限59(第1格留当前画笔)
static void brushHistPush(const BrushHistEntry& e){
    s_brushHist.erase(std::remove_if(s_brushHist.begin(),s_brushHist.end(),
        [&](const BrushHistEntry& x){return brushHistSame(x,e);}),s_brushHist.end());
    s_brushHist.insert(s_brushHist.begin(),e);
    if(s_brushHist.size()>59)s_brushHist.resize(59);
}
// (#2862) 实际绘画收尾: 装载20秒规则快照(参数保持20秒未修改→入队)
static void editorBrushHistArm(){
    s_brushHistPending.snap = brushHistFromCtx(editorCtx());
    s_brushHistPending.steadySince = ImGui::GetTime();
    s_brushHistPending.armed = true;
}

void editorBrushHistoryTick(){
    // (#2862) 历史按钮悬浮状态每帧重置(画笔面板悬停时设置, 独立预览窗消费;
    // 放tick保证面板未渲染/工具切走时不残留悬浮预览框)
    s_hoveredHist = -1;
    s_hoveredShape = -1;   // (#2996) 笔刷形状悬浮同口径每帧重置
    if(!s_brushHistPending.armed)return;
    BrushHistEntry cur = brushHistFromCtx(editorCtx());
    if(!brushHistSame(cur,s_brushHistPending.snap)){  // 参数已修改→取消
        s_brushHistPending.armed = false;
        return;
    }
    if(ImGui::GetTime()-s_brushHistPending.steadySince > 20.0){  // 保留超20秒未修改→入队
        brushHistPush(s_brushHistPending.snap);
        s_brushHistPending.armed = false;
    }
}

void editorBrushHistoryRecordSave(){
    brushHistPush(brushHistFromCtx(editorCtx()));
}

static void renderBrushPreviewTexture(BrushPreviewCache& cache, float brushSize, float hardness,
                                       float opacity, float flow, int shape, const uint8_t color[4],
                                       int texW, int texH, bool horizontal=true) {
    // 检查是否需要重新渲染
    bool needRerender = !cache.valid || cache.w != texW || cache.h != texH ||
        cache.sz != brushSize || cache.hd != hardness || cache.op != opacity ||
        cache.fl != flow || cache.sh != shape ||
        cache.col[0]!=color[0] || cache.col[1]!=color[1] || cache.col[2]!=color[2] || cache.col[3]!=color[3];
    if(!needRerender && cache.tex != render::INVALID_TEX) return;
    if(!render::g_backend) return;

    // 完全GPU渲染: 用GPU paintDabs在临时纹理上画笔迹, 与实际画笔效果完全一致
    // (#15233回归: 半径尺度保持原口径 size*0.2 — 预设2~60等小尺寸仍能分辨粗细; 曾按画布
    // 动态上限归一, 使全部预设缩略图饱和成同一粗细, "复原/换画笔"看似失效)
    float maxR = texH * 0.3f;
    float renderRadius = std::clamp(brushSize * 0.5f * 0.4f, 2.0f, maxR);
    // (#14072-5) opacity=有效笔迹透明度(经#14072-8双向同步≡前景色alpha通道,
    // 调用方传入; 单次施加 — 不再乘color[3]避免alpha²暗淡, 同#14072-1语义)
    float dabOpacity = opacity * flow;
    float dabSpacing = std::max(1.0f, ((shape == 2) ? renderRadius * 0.25f : renderRadius * 0.1f));

    // 收集dab位置 (波浪线)
    std::vector<float> dabX, dabY;
    if(horizontal) {
        float midY = texH * 0.5f;
        for(float x = 2.f; x < texW - 2.f; x += dabSpacing) {
            float t = x / (float)(texW - 4);
            float y = midY + sinf(t * 3.14159265f * 4.f) * texH * 0.2f;
            dabX.push_back(x); dabY.push_back(y);
        }
    } else {
        float midX = texW * 0.5f;
        for(float y = 2.f; y < texH - 2.f; y += dabSpacing) {
            float t = y / (float)(texH - 4);
            float x = midX + sinf(t * 3.14159265f * 4.f) * texW * 0.15f;
            dabX.push_back(x); dabY.push_back(y);
        }
    }

    // 创建/重建预览GPU纹理 (支持RT)
    if(cache.tex != render::INVALID_TEX) {
        render::g_backend->destroyTexture(cache.tex);
        cache.tex = render::INVALID_TEX;
    }
    cache.tex = render::g_backend->createStagingTexture(texW, texH);
    if(cache.tex == render::INVALID_TEX) return;

    // 清除纹理为透明
    render::g_backend->beginPaintTarget(cache.tex);
    render::g_backend->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
    render::g_backend->endPaintTarget();

    // GPU paintDabs — 与实际画笔完全一致的渲染路径
    float cr = color[0] / 255.f, cg = color[1] / 255.f, cb = color[2] / 255.f;

    // 喷枪需要多次pass模拟时间累积 (每个pass不同frameSeed)
    // 粉笔现在走MAX blend路径, 单pass即可
    int numPasses = (shape == 2) ? 6 : 1;
    for(int pass = 0; pass < numPasses; pass++) {
        render::g_backend->beginPaintTarget(cache.tex);
        render::g_backend->paintDabs(dabX.data(), dabY.data(), (int)dabX.size(),
                                     renderRadius, hardness, dabOpacity,
                                     cr, cg, cb, 0, texW, texH, render::INVALID_TEX, shape);
        render::g_backend->endPaintTarget();
    }

    cache.w = texW;
    cache.h = texH;
    cache.sz = brushSize; cache.hd = hardness; cache.op = opacity;
    cache.fl = flow; cache.sh = shape;
    cache.col[0]=color[0]; cache.col[1]=color[1]; cache.col[2]=color[2]; cache.col[3]=color[3];
    cache.valid = true;
}

static void cleanupBrushPreviewCache() {
    if(render::g_backend) {
        for(int i=0;i<12;i++) {
            if(s_presetPreviewCache[i].tex != render::INVALID_TEX) {
                render::g_backend->destroyTexture(s_presetPreviewCache[i].tex);
                s_presetPreviewCache[i].tex = render::INVALID_TEX;
            }
        }
        for(int i=0;i<60;i++) {   // (#2862) 历史画笔图标缓存
            if(s_histPreviewCache[i].tex != render::INVALID_TEX) {
                render::g_backend->destroyTexture(s_histPreviewCache[i].tex);
                s_histPreviewCache[i].tex = render::INVALID_TEX;
            }
        }
    }
    for(int i=0;i<12;i++) s_presetPreviewCache[i].valid = false;
    for(int i=0;i<60;i++) s_histPreviewCache[i].valid = false;   // (#2862)
}

// ============================================================================
// GPU渲染笔刷形状图标 (喷枪/粉笔): 用实际GPU paintDabs渲染单个dab作为图标
// ============================================================================
struct ShapeIconCache {
    render::TexHandle tex = render::INVALID_TEX;
    int shape = -1;
    ImU32 col = 0;
    int size = 0;
};
static ShapeIconCache s_shapeIconCache[4]; // 按shape索引

static render::TexHandle getBrushShapeIconGPU(int shape, ImU32 col, int iconSize) {
    if (!render::g_backend || iconSize <= 0) return render::INVALID_TEX;
    int idx = shape; // 0..3
    ShapeIconCache& cache = s_shapeIconCache[idx];
    // 检查缓存: 参数未变则复用
    if (cache.tex != render::INVALID_TEX && cache.shape == shape &&
        cache.col == col && cache.size == iconSize) {
        return cache.tex;
    }
    // 重建
    if (cache.tex != render::INVALID_TEX) {
        render::g_backend->destroyTexture(cache.tex);
        cache.tex = render::INVALID_TEX;
    }
    cache.tex = render::g_backend->createStagingTexture(iconSize, iconSize);
    if (cache.tex == render::INVALID_TEX) return render::INVALID_TEX;

    // 清除纹理为透明
    render::g_backend->beginPaintTarget(cache.tex);
    render::g_backend->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
    render::g_backend->endPaintTarget();

    // 在中心放置单个dab — 模拟"原地画1帧的笔迹"
    float cr = ((col >> IM_COL32_R_SHIFT) & 0xFF) / 255.f;
    float cg = ((col >> IM_COL32_G_SHIFT) & 0xFF) / 255.f;
    float cb = ((col >> IM_COL32_B_SHIFT) & 0xFF) / 255.f;
    float ca = ((col >> IM_COL32_A_SHIFT) & 0xFF) / 255.f;

    float radius = iconSize * 0.42f;
    float cx = iconSize * 0.5f, cy = iconSize * 0.5f;
    // 喷枪需要多次pass以填充颗粒密度; 粉笔现在用MAX blend, 2次pass增加噪声多样性
    // 其他形状(MAX blend)单pass足够
    int numPasses = (shape == 2) ? 6 : (shape == 3) ? 2 : 1;
    for (int pass = 0; pass < numPasses; pass++) {
        render::g_backend->beginPaintTarget(cache.tex);
        float dabX = cx, dabY = cy;
        render::g_backend->paintDabs(&dabX, &dabY, 1,
                                     radius, 0.5f, ca,
                                     cr, cg, cb, 0, iconSize, iconSize,
                                     render::INVALID_TEX, shape);
        render::g_backend->endPaintTarget();
    }

    cache.shape = shape;
    cache.col = col;
    cache.size = iconSize;
    return cache.tex;
}

static void cleanupShapeIconCache() {
    if (render::g_backend) {
        for (int i = 0; i < 4; i++) {
            if (s_shapeIconCache[i].tex != render::INVALID_TEX) {
                render::g_backend->destroyTexture(s_shapeIconCache[i].tex);
                s_shapeIconCache[i].tex = render::INVALID_TEX;
            }
            s_shapeIconCache[i].shape = -1;
        }
    }
}

// (#14332) 矢量图线框/曲线拖拽预览dab: GPU渲染单个dab(与实际笔迹同一
// paintDabs路径, 含形状/硬度/透明度), 拖拽预览逐dab AddImage缩放绘制。
// 按 shape/颜色/硬度/透明度 指纹缓存(拖拽期参数稳定→单纹理复用)
static struct DabIconCache {
    render::TexHandle tex = render::INVALID_TEX;
    int shape = -1;
    uint8_t col[4] = {0,0,0,0};
    float hd = -1.f, op = -1.f;
} s_dabIconCache;

ImTextureID editorDabIconTexture(int shape, const uint8_t col[4],
                                 float hardness, float opacity){
    if(!render::g_backend)return (ImTextureID)nullptr;
    if(s_dabIconCache.tex != render::INVALID_TEX && s_dabIconCache.shape == shape &&
       !memcmp(s_dabIconCache.col,col,4) && s_dabIconCache.hd == hardness &&
       s_dabIconCache.op == opacity)
        return toImTex(s_dabIconCache.tex);
    const int sz = 64;
    if(s_dabIconCache.tex == render::INVALID_TEX){
        s_dabIconCache.tex = render::g_backend->createStagingTexture(sz,sz);
        if(s_dabIconCache.tex == render::INVALID_TEX)return (ImTextureID)nullptr;
    }
    render::g_backend->beginPaintTarget(s_dabIconCache.tex);
    render::g_backend->clearCurrentTarget(0.f,0.f,0.f,0.f);
    render::g_backend->endPaintTarget();
    // 中心单个dab, 半径贴近纹理边界(AddImage按dab半径缩放绘制)
    float dabX = (float)sz*0.5f, dabY = (float)sz*0.5f;
    float radius = (float)sz*0.5f;
    // 喷枪多pass填充颗粒密度(同笔迹预览口径); 其他形状单pass
    int passes = (shape == 2) ? 6 : 1;
    for(int p = 0; p < passes; p++){
        render::g_backend->beginPaintTarget(s_dabIconCache.tex);
        render::g_backend->paintDabs(&dabX,&dabY,1, radius, hardness, opacity,
                                      col[0]/255.f,col[1]/255.f,col[2]/255.f,
                                      0, sz, sz, render::INVALID_TEX, shape);
        render::g_backend->endPaintTarget();
    }
    s_dabIconCache.shape = shape;
    memcpy(s_dabIconCache.col,col,4);
    s_dabIconCache.hd = hardness;
    s_dabIconCache.op = opacity;
    return toImTex(s_dabIconCache.tex);
}

// ============================================================================
// 矢量图标
// ============================================================================
// 图标按钮主题色 — 复用媒体面板的 mp 系列主题派生色,
// 默认主题返回编辑器原硬编码色(外观零变化), 自定义主题由 bg/text/accent 派生
static ImU32 eIc(int a){return mpIcon(a);}          // 图标默认 (原 200,200,210)
static ImU32 eIcHi(int a){return mpTextHi(a);}      // 图标高亮/选中 (原 255,255,255)
static ImU32 eIcDim(int a){return mpTextDim2(a);}   // 图标禁用/弱化 (原 120,120,130)
static ImU32 eHov(int a){return mpHov(a);}          // 悬停底 (原 60,60,70,180/200)
static ImU32 eSel(int a){return mpSelBg(a);}        // 选中底 (原 80,140,220)
static ImU32 eInfoBlue(int a){return mpInfoBlue(a);}// 动画帧状态 (原 120,200,255)
static ImU32 eLockYellow(int a){return mpEqNeg(a);} // 锁定状态黄 (原 255,200,80)
// 笔刷形状图标绘制: shape 0=圆形 1=斜条 2=喷枪 3=粉笔
static void drawBrushShapeIcon(ImDrawList*dl,const ImVec2&c,float s,int shape,ImU32 col){
    float cx=c.x,cy=c.y,halfS=s*0.5f;
    switch(shape){
    case 0: // 圆形: 纯实心圆 (无外环)
        dl->AddCircleFilled(c,halfS*0.8f,col,24);
        break;
    case 1: { // 斜条: 45度窄平行四边形 (粗斜线)
        float c45=0.7071f,s45=0.7071f;
        float len=halfS*0.8f, wd=halfS*0.3f;
        // 平行四边形4角 (局部坐标系), 旋转45度到屏幕
        float lxs[4]={len,-len,-len,len};
        float lys[4]={wd,wd,-wd,-wd};
        dl->AddQuadFilled(
            {cx+(-lxs[0]*c45+lys[0]*s45), cy+(lxs[0]*s45+lys[0]*c45)},
            {cx+(-lxs[1]*c45+lys[1]*s45), cy+(lxs[1]*s45+lys[1]*c45)},
            {cx+(-lxs[2]*c45+lys[2]*s45), cy+(lxs[2]*s45+lys[2]*c45)},
            {cx+(-lxs[3]*c45+lys[3]*s45), cy+(lxs[3]*s45+lys[3]*c45)},
            col);
        break;}
    case 2: { // 喷枪: GPU渲染实际颗粒效果
        int iconSize = (int)(s * 1.1f);
        render::TexHandle tex = getBrushShapeIconGPU(2, col, iconSize);
        if (tex != render::INVALID_TEX) {
            ImTextureID tid = toImTex(tex);
            if (tid) {
                dl->AddImage(tid, {cx - s*0.5f, cy - s*0.5f}, {cx + s*0.5f, cy + s*0.5f},
                             ImVec2(0, 0), ImVec2(1, 1));
                break;
            }
        }
        // fallback: 矢量绘制
        float r = halfS * 0.85f;
        ImU32 cr = (col >> IM_COL32_R_SHIFT) & 0xFF;
        ImU32 cg = (col >> IM_COL32_G_SHIFT) & 0xFF;
        ImU32 cb = (col >> IM_COL32_B_SHIFT) & 0xFF;
        dl->AddCircleFilled(c, r, IM_COL32(cr, cg, cb, 35), 20);
        dl->AddCircleFilled(c, r * 0.60f, IM_COL32(cr, cg, cb, 90), 20);
        dl->AddCircleFilled(c, r * 0.30f, IM_COL32(cr, cg, cb, 200), 20);
        dl->AddCircleFilled(c, r * 0.12f, col, 20);
        break;
    }
    case 3: { // 粉笔: GPU渲染实际颗粒效果
        int iconSize = (int)(s * 1.1f);
        render::TexHandle tex = getBrushShapeIconGPU(3, col, iconSize);
        if (tex != render::INVALID_TEX) {
            ImTextureID tid = toImTex(tex);
            if (tid) {
                dl->AddImage(tid, {cx - s*0.5f, cy - s*0.5f}, {cx + s*0.5f, cy + s*0.5f},
                             ImVec2(0, 0), ImVec2(1, 1));
                break;
            }
        }
        // fallback: 矢量绘制
        float c45 = 0.7071f, s45 = 0.7071f;
        float len = halfS * 0.8f, wd = halfS * 0.3f;
        float lxs[4] = {len, -len, -len, len};
        float lys[4] = {wd, wd, -wd, -wd};
        dl->AddQuadFilled(
            {cx + (-lxs[0]*c45 + lys[0]*s45), cy + (lxs[0]*s45 + lys[0]*c45)},
            {cx + (-lxs[1]*c45 + lys[1]*s45), cy + (lxs[1]*s45 + lys[1]*c45)},
            {cx + (-lxs[2]*c45 + lys[2]*s45), cy + (lxs[2]*s45 + lys[2]*c45)},
            {cx + (-lxs[3]*c45 + lys[3]*s45), cy + (lxs[3]*s45 + lys[3]*c45)},
            col);
        float headX_local = -len, headY_local = 0;
        float headX_screen = cx + (-headX_local*c45 + headY_local*s45);
        float headY_screen = cy + (headX_local*s45 + headY_local*c45);
        dl->AddCircleFilled({headX_screen, headY_screen}, wd, col, 16);
        break;
    }
    }
}
enum EdIcon{EDI_Brush,EDI_Eraser,EDI_Fill,EDI_Gradient,EDI_Text,EDI_Picker,EDI_SelRect,EDI_SelLasso,EDI_SelMagic,EDI_SelEllipse,EDI_Move,EDI_Hand,EDI_Zoom,
    // 图层操作图标
    EDI_LayerUp,EDI_LayerDown,EDI_MergeLayers,EDI_Delete,EDI_AddLayer,EDI_Duplicate,
    EDI_Visible,EDI_Hidden,EDI_Edit,EDI_FgColor,EDI_BgColor,
    // 面板功能图标
    EDI_Adjust,EDI_Filter,EDI_Canvas,EDI_AI,EDI_Undo,EDI_Redo,EDI_PlaceText,
    // 新增功能图标
    EDI_LayerScale, // 滚轮缩放图层: 平行四边形+上下箭头
    EDI_SaveAs,     // 另存为: 软盘图标
    EDI_Curve,      // 线框工具: 贝塞尔曲线
    EDI_Invert,     // 反选: 虚线方框(内部实心)
    EDI_Lock,       // 锁定: 闭合挂锁
    EDI_Unlock,     // 解锁: 开口挂锁
    EDI_FlipH,      // 水平翻转: 左右箭头
    EDI_FlipV,      // 垂直翻转: 上下箭头
    // 动画模式图标
    EDI_AnimMode,   // 动画模式开关: 播放三角+胶片孔
    EDI_AnimFrame,  // 动画帧标记: 胶片帧
    // 链接图标 (图层多选)
    EDI_LinkOn,     // 链接(已选中): 上下双椭圆均闭合
    EDI_LinkOff,    // 链接(未选中): 上椭圆顶部开口
    // (#2955) 页面图层图标
    EDI_PageExpand,   // 页折叠态: 右指三角
    EDI_PageCollapse, // 页展开态: 下指三角
};
static void drawIcon(ImDrawList*dl,EdIcon ic,const ImVec2&c,float s,ImU32 col){
    float cx=c.x,cy=c.y;
    auto P=[&](float sx,float sy)->ImVec2{return{cx+(sx-12)/12*s,cy+(sy-12)/12*s};};
    float tk=s*0.09f;
    switch(ic){
    case EDI_Brush:{ // 画笔: 斜条笔身 + 尖头朝左下
        float c45=0.7071f,s45=0.7071f;
        float len=s*0.46f, wd=s*0.138f;
        float lxs[4]={len,-len,-len,len};
        float lys[4]={wd,wd,-wd,-wd};
        dl->AddQuadFilled(
            {cx+(-lxs[0]*c45+lys[0]*s45), cy+(lxs[0]*s45+lys[0]*c45)},
            {cx+(-lxs[1]*c45+lys[1]*s45), cy+(lxs[1]*s45+lys[1]*c45)},
            {cx+(-lxs[2]*c45+lys[2]*s45), cy+(lxs[2]*s45+lys[2]*c45)},
            {cx+(-lxs[3]*c45+lys[3]*s45), cy+(lxs[3]*s45+lys[3]*c45)},
            col);
        // 尖头: 左下端三角形 (笔尖朝左下延伸)
        // 左下端在局部坐标 (-len, 0): 旋转45°后屏幕坐标 = (cx+len*c45, cy-len*s45) 不对
        // 局部(-len,0): screen_x = cx+(-(-len)*c45+0*s45) = cx+len*c45, screen_y = cy+((-len)*s45+0*c45) = cy-len*s45
        // 这是右上! 需要局部(len,0)才是左下
        float tipX_local=len, tipY_local=0;
        float tipX_screen=cx+(-tipX_local*c45+tipY_local*s45); // cx-len*c45
        float tipY_screen=cy+(tipX_local*s45+tipY_local*c45);   // cy+len*s45
        // 尖头延伸点: 更远的左下
        float ex_local=len+s*0.15f, ey_local=0;
        float ex_screen=cx+(-ex_local*c45+ey_local*s45);
        float ey_screen=cy+(ex_local*s45+ey_local*c45);
        // 笔身底端两侧
        float p1x=cx+(-(len)*c45+wd*s45);
        float p1y=cy+((len)*s45+wd*c45);
        float p2x=cx+(-(len)*c45-wd*s45);
        float p2y=cy+((len)*s45-wd*c45);
        dl->AddTriangleFilled({ex_screen,ey_screen},{p1x,p1y},{p2x,p2y},col);
        break;}
    case EDI_Eraser:dl->AddQuad(P(5,12),P(11,6),P(18,13),P(12,19),col,tk);break;
    case EDI_Fill:dl->AddQuadFilled(P(6,10),P(18,10),P(16,20),P(8,20),col);dl->AddLine(P(18,10),P(20,7),col,tk);dl->AddCircleFilled(P(8,22),s*0.1f,col,6);break;
    case EDI_Gradient:for(int i=0;i<8;i++){float t=(float)i/8;uint8_t v=(uint8_t)(60+t*180);float xa=5.f+i*1.75f,xb=5.f+(i+1)*1.75f;dl->AddRectFilled(P(xa,6),P(xb,18),IM_COL32(v,v,v,255));}dl->AddRect(P(5,6),P(19,18),IM_COL32(40,40,50,255),0,tk,0);break;
    case EDI_Text:dl->AddLine(P(6,7),P(18,7),col,tk*1.5f);dl->AddLine(P(12,7),P(12,18),col,tk*1.5f);dl->AddLine(P(9,18),P(15,18),col,tk*1.5f);break;
    case EDI_Picker:{ // 取色器: 经典滴管 — 粗圆头(右上) + 渐缩管身 + 尖头(左下) (放大10%)
        // 滴管管身: 从右上的圆头到左下的尖头, 用多段渐缩矩形填充
        ImVec2 headC=P(16.4f,6.8f); // 球头中心(放大10%)
        ImVec2 tip=P(6.1f,16.8f);   // 尖端
        float headR=s*0.22f;        // 放大10%
        // 方向
        float dx=tip.x-headC.x, dy=tip.y-headC.y;
        float dlen=sqrtf(dx*dx+dy*dy);
        float nx=dx/dlen, ny=dy/dlen;
        float px=-ny, py=nx; // 垂直方向
        // 管身用3段渐缩四边形
        float w0=s*0.099f+1.1f, w1=s*0.066f+1.1f, w2=s*0.033f+1.1f, w3=s*0.011f+1.1f;
        ImVec2 p0={headC.x+nx*headR*0.5f, headC.y+ny*headR*0.5f};
        ImVec2 p1={p0.x+nx*dlen*0.3f, p0.y+ny*dlen*0.3f};
        ImVec2 p2={p0.x+nx*dlen*0.65f, p0.y+ny*dlen*0.65f};
        ImVec2 p3=tip;
        dl->AddQuadFilled(
            {p0.x+px*w0,p0.y+py*w0},{p0.x-px*w0,p0.y-py*w0},
            {p1.x-px*w1,p1.y-py*w1},{p1.x+px*w1,p1.y+py*w1},col);
        dl->AddQuadFilled(
            {p1.x+px*w1,p1.y+py*w1},{p1.x-px*w1,p1.y-py*w1},
            {p2.x-px*w2,p2.y-py*w2},{p2.x+px*w2,p2.y+py*w2},col);
        dl->AddQuadFilled(
            {p2.x+px*w2,p2.y+py*w2},{p2.x-px*w2,p2.y-py*w2},
            {p3.x-px*w3,p3.y-py*w3},{p3.x+px*w3,p3.y+py*w3},col);
        // 球头(空心圆, 线宽同管身)
        dl->AddCircle(headC,headR,col,16,s*0.09f);
        // 尖端高亮线
        dl->AddLine(p2,tip,col,tk*0.8f);
        break;}
    case EDI_SelRect:{float x0=cx-s*0.6f,x1=cx+s*0.6f,y0=cy-s*0.55f,y1=cy+s*0.55f,d=s*0.16f;for(float p=x0;p<x1;p+=d*2){float e=std::min(p+d,x1);dl->AddLine({p,y0},{e,y0},col,tk);dl->AddLine({p,y1},{e,y1},col,tk);}for(float p=y0;p<y1;p+=d*2){float e=std::min(p+d,y1);dl->AddLine({x0,p},{x0,e},col,tk);dl->AddLine({x1,p},{x1,e},col,tk);}break;}
    case EDI_SelEllipse:{for(int i=0;i<24;i+=2){float a0=i*2.f*3.14159265f/24,a1=(i+1)*2.f*3.14159265f/24;dl->AddLine({cx+cosf(a0)*s*0.6f,cy+sinf(a0)*s*0.5f},{cx+cosf(a1)*s*0.6f,cy+sinf(a1)*s*0.5f},col,tk);}break;}
    case EDI_SelLasso:{dl->PathClear();for(int i=0;i<=20;i++){float t=(float)i/20,a=t*2.f*3.14159265f,r=s*(0.5f+0.08f*sinf(a*3));dl->PathLineTo({cx+cosf(a)*r*0.9f,cy+sinf(a)*r*0.6f-s*0.05f});}dl->PathStroke(col,tk,ImDrawFlags_Closed);break;}
    case EDI_SelMagic:{ // 魔术棒: 经典魔杖 — 4条短线闪光(发光端) + 细杆, 棒子精确穿过闪光中心
        ImVec2 starC=P(15,7);
        // 棒子: 从闪光中心(starC)延伸到左下
        ImVec2 stickEnd=P(6,18);
        float sdx=stickEnd.x-starC.x, sdy=stickEnd.y-starC.y;
        float sdlen=sqrtf(sdx*sdx+sdy*sdy);
        float snx=sdx/sdlen, sny=sdy/sdlen;
        float spx=-sny, spy=snx;
        // 棒子从starC精确出发, 3段渐缩
        ImVec2 s0=starC;
        ImVec2 s1={s0.x+snx*sdlen*0.35f, s0.y+sny*sdlen*0.35f};
        ImVec2 s2={s0.x+snx*sdlen*0.7f, s0.y+sny*sdlen*0.7f};
        float bw0=s*0.09f, bw1=s*0.07f, bw2=s*0.06f;
        dl->AddQuadFilled(
            {s0.x+spx*bw0,s0.y+spy*bw0},{s0.x-spx*bw0,s0.y-spy*bw0},
            {s1.x-spx*bw1,s1.y-spy*bw1},{s1.x+spx*bw1,s1.y+spy*bw1},col);
        dl->AddQuadFilled(
            {s1.x+spx*bw1,s1.y+spy*bw1},{s1.x-spx*bw1,s1.y-spy*bw1},
            {s2.x-spx*bw2,s2.y-spy*bw2},{s2.x+spx*bw2,s2.y+spy*bw2},col);
        dl->AddQuadFilled(
            {s2.x+spx*bw2,s2.y+spy*bw2},{s2.x-spx*bw2,s2.y-spy*bw2},
            {stickEnd.x-spx*bw2*0.5f,stickEnd.y-spy*bw2*0.5f},
            {stickEnd.x+spx*bw2*0.5f,stickEnd.y+spy*bw2*0.5f},col);
        // 5条短线闪光 (五芒星, 从starC向5方向辐射, 72°间隔)
        float fl=s*0.28f;  // 线长度
        float fw=s*0.07f;  // 线宽
        float gap2=3.0f;    // 中心固定3像素间隙, 确保5条线分开
        for(int k=0;k<5;k++){
            float ang=-3.14159265f*0.5f+36.f*3.14159265f/180.f+k*2.f*3.14159265f/5.f; // 从正上方偏移36°开始, 72°间隔
            float ddx=cosf(ang), ddy=sinf(ang);
            // 垂直方向(用于线宽)
            float ppx=-ddy, ppy=ddx;
            // 内端=starC+gap2*dir, 外端=starC+(gap2+fl)*dir
            float inX=starC.x+gap2*ddx, inY=starC.y+gap2*ddy;
            float outX=starC.x+(gap2+fl)*ddx, outY=starC.y+(gap2+fl)*ddy;
            dl->AddQuadFilled(
                {inX+ppx*fw*0.5f,inY+ppy*fw*0.5f},
                {inX-ppx*fw*0.5f,inY-ppy*fw*0.5f},
                {outX-ppx*fw*0.5f,outY-ppy*fw*0.5f},
                {outX+ppx*fw*0.5f,outY+ppy*fw*0.5f},col);
        }
        break;}
    case EDI_Move:{ // 移动/缩放: 4个箭头向外 + 底部灰色横线(图层)
        float cx2=cx+1.f, cy2=cy-3.f;
        float ah=s*0.21f;
        float halfH=s*0.21f;
        float gap=s*0.28f+1.f; // 4个箭头各向外移动1px
        // 左箭头(尖端朝左/向外)
        dl->AddTriangleFilled({cx2-gap,cy2-ah}, {cx2-gap,cy2+ah}, {cx2-gap-halfH,cy2}, col);
        // 右箭头(尖端朝右/向外): 缩小1px
        float ahR=ah-1.f, halfHR=halfH-1.f;
        dl->AddTriangleFilled({cx2+gap+1.f,cy2-ahR}, {cx2+gap+1.f,cy2+ahR}, {cx2+gap+halfHR,cy2}, col);
        // 上箭头(尖端朝上/向外): 缩小1px
        dl->AddTriangleFilled({cx2-ahR,cy2-gap-1.f}, {cx2+ahR,cy2-gap-1.f}, {cx2,cy2-gap-halfHR}, col);
        // 下箭头(尖端朝下/向外)
        dl->AddTriangleFilled({cx2-ah,cy2+gap}, {cx2+ah,cy2+gap}, {cx2,cy2+gap+halfH}, col);
        // 底部辅助横线 (代表图层底) — 主题派生
        ImU32 grayCol=mpIconAux(255);
        float lineLen=s*0.5f;
        float lineT=s*0.08f+1.f;
        float botY=cy+s*0.55f;
        dl->AddLine({cx2-lineLen,botY},{cx2+lineLen,botY},grayCol,lineT);
        break;}
    case EDI_Hand:{ // 平移: 4个箭头向外(中心为空)
        float cx2=cx+1.f, cy2=cy-1.f;
        float ah=s*0.23f;
        float halfH=s*0.23f;
        float gap=s*0.30f+1.f; // 4个箭头各向外移动1px
        // 左箭头(尖端朝左/向外)
        dl->AddTriangleFilled({cx2-gap,cy2-ah}, {cx2-gap,cy2+ah}, {cx2-gap-halfH,cy2}, col);
        // 右箭头(尖端朝右/向外): 右侧底边左移1px
        float ahR=ah-1.f, halfHR=halfH-1.f;
        dl->AddTriangleFilled({cx2+gap,cy2-ahR}, {cx2+gap,cy2+ahR}, {cx2+gap+halfHR,cy2}, col);
        // 上箭头(尖端朝上/向外): 底边下移1px
        dl->AddTriangleFilled({cx2-ahR,cy2-gap}, {cx2+ahR,cy2-gap}, {cx2,cy2-gap-halfHR}, col);
        // 下箭头(尖端朝下/向外)
        dl->AddTriangleFilled({cx2-ah,cy2+gap}, {cx2+ah,cy2+gap}, {cx2,cy2+gap+halfH}, col);
        break;}
    case EDI_Zoom:{float lr=s*0.35f;ImVec2 lc={cx-s*0.12f,cy-s*0.12f};dl->AddCircle(lc,lr,col,16,s*0.1f);dl->AddLine({lc.x+lr*0.7f,lc.y+lr*0.7f},{cx+s*0.35f,cy+s*0.35f},col,s*0.13f);float ph=s*0.13f;dl->AddLine({lc.x-ph,lc.y},{lc.x+ph,lc.y},col,s*0.08f);dl->AddLine({lc.x,lc.y-ph},{lc.x,lc.y+ph},col,s*0.08f);break;}
    // 图层操作图标
    case EDI_LayerUp:{ // 上移: 空心向上箭头(轮廓描边, 不填充) — #13498
        float a=s*0.425f; // 图标整体缩小15%(风主令#13500)
        float y0=cy-a*0.86f, y1=cy+a*0.86f;
        float w=a*0.74f, h=a*0.42f, sw=a*0.24f;
        dl->PathClear();
        dl->PathLineTo({cx,y0});
        dl->PathLineTo({cx+w,y0+h});
        dl->PathLineTo({cx+sw,y0+h});
        dl->PathLineTo({cx+sw,y1});
        dl->PathLineTo({cx-sw,y1});
        dl->PathLineTo({cx-sw,y0+h});
        dl->PathLineTo({cx-w,y0+h});
        dl->PathStroke(col,s*0.085f,ImDrawFlags_Closed); // 闭合轮廓描边=空心箭头(本imgui无PathLoop), 粗细随图标缩小15%
        break;}
    case EDI_LayerDown:{ // 下移: 空心向下箭头(轮廓描边, 不填充) — #13498
        float a=s*0.425f; // 图标整体缩小15%(风主令#13500)
        float y0=cy-a*0.86f, y1=cy+a*0.86f;
        float w=a*0.74f, h=a*0.42f, sw=a*0.24f;
        dl->PathClear();
        dl->PathLineTo({cx,y1});
        dl->PathLineTo({cx+w,y1-h});
        dl->PathLineTo({cx+sw,y1-h});
        dl->PathLineTo({cx+sw,y0});
        dl->PathLineTo({cx-sw,y0});
        dl->PathLineTo({cx-sw,y1-h});
        dl->PathLineTo({cx-w,y1-h});
        dl->PathStroke(col,s*0.085f,ImDrawFlags_Closed); // 闭合轮廓描边=空心箭头(本imgui无PathLoop), 粗细随图标缩小15%
        break;}
    case EDI_MergeLayers:{ // 合并图层: 上方3条暗横线(多图层)汇聚 → 下方1条粗横线(合一)
        float a=s*0.5f;
        ImU32 grayCol=mpIconAuxDim(255); // 暗辅助线 — 主题派生
        float lineT=s*0.08f;
        float lens[3]={a*0.5f,a*0.7f,a*0.85f};
        for(int i=0;i<3;i++){
            float y=cy-a*0.62f+i*a*0.26f;
            dl->AddLine({cx-lens[i],y},{cx+lens[i],y},grayCol,lineT);
        }
        // 下方: 合并结果(1条粗横线, 主色)
        float botY=cy+a*0.62f;
        dl->AddLine({cx-a*0.85f,botY},{cx+a*0.85f,botY},col,s*0.14f);
        break;}
    case EDI_Delete:{ // 去除圆圈，大叉改小20%
        float a=s*0.44f; // 原来0.55*0.8=0.44
        dl->AddLine({cx-a,cy-a},{cx+a,cy+a},col,s*0.1f);
        dl->AddLine({cx+a,cy-a},{cx-a,cy+a},col,s*0.1f);
        break;}
    case EDI_AnimMode:{ // 动画模式: 胶片边框(上下孔) + 播放三角
        float a=s*0.5f;
        // 胶片外框
        dl->AddRect({cx-a,cy-a*0.8f},{cx+a,cy+a*0.8f},col,0,s*0.07f,0);
        // 上/下胶片孔(3对)
        float holeT=s*0.055f;
        float holeY1=cy-a*0.55f, holeY2=cy+a*0.55f;
        for(int i=-1;i<=1;i++){
            float hx=cx+i*a*0.5f;
            dl->AddRectFilled({hx-holeT,holeY1-holeT},{hx+holeT,holeY1+holeT},col);
            dl->AddRectFilled({hx-holeT,holeY2-holeT},{hx+holeT,holeY2+holeT},col);
        }
        // 中央播放三角(向右)
        float triW=a*0.36f, triH=a*0.4f;
        dl->AddTriangleFilled({cx-triW*0.5f,cy-triH},{cx-triW*0.5f,cy+triH},{cx+triW,cy},col);
        break;}
    case EDI_AnimFrame:{ // 动画帧: 胶片帧(上下孔+中央画面矩形)
        float a=s*0.5f;
        dl->AddRect({cx-a,cy-a*0.8f},{cx+a,cy+a*0.8f},col,0,s*0.07f,0);
        float holeT=s*0.05f;
        float holeY1=cy-a*0.55f, holeY2=cy+a*0.55f;
        for(int i=-1;i<=1;i++){
            float hx=cx+i*a*0.6f;
            dl->AddRectFilled({hx-holeT,holeY1-holeT},{hx+holeT,holeY1+holeT},col);
            dl->AddRectFilled({hx-holeT,holeY2-holeT},{hx+holeT,holeY2+holeT},col);
        }
        // 中央画面(实心小矩形)
        dl->AddRectFilled({cx-a*0.5f,cy-a*0.3f},{cx+a*0.5f,cy+a*0.3f},col);
        break;}
    case EDI_AddLayer:{ // 无边框十字，80%大小
        float a=s*0.44f; // 0.55*0.8
        dl->AddLine({cx,cy-a},{cx,cy+a},col,s*0.12f);
        dl->AddLine({cx-a,cy},{cx+a,cy},col,s*0.12f);
        break;}
    case EDI_Duplicate:{float a=s*0.5f;dl->AddRect({cx-a*0.5f,cy-a*0.8f},{cx+a,cy+a*0.8f},mpTextDim2(200),0,s*0.05f,0);dl->AddRectFilled({cx-a,cy-a*0.4f},{cx+a*0.5f,cy+a},col);break;} // 虚影 主题派生
    case EDI_Visible:{ // 眼睛: 上下弧线+瞳孔
        float ew=s*0.55f,eh=s*0.35f;
        // 上弧线 (从左到右弧形)
        dl->PathClear();
        for(int i=0;i<=12;i++){
            float t=(float)i/12,ang=t*3.14159265f;
            dl->PathLineTo({cx-ew+2*ew*t,cy-eh*sinf(ang)});
        }
        dl->PathStroke(col,s*0.08f,0);
        // 下弧线
        dl->PathClear();
        for(int i=0;i<=12;i++){
            float t=(float)i/12,ang=t*3.14159265f;
            dl->PathLineTo({cx-ew+2*ew*t,cy+eh*sinf(ang)});
        }
        dl->PathStroke(col,s*0.08f,0);
        // 瞳孔
        dl->AddCircleFilled(c,s*0.13f,col,10);
        break;}
    case EDI_Hidden:{ // 眼睛划线
        float ew=s*0.55f,eh=s*0.35f;
        ImU32 dimCol=mpTextDim2(200); // 暗弧线 — 主题派生
        // 上弧线
        dl->PathClear();
        for(int i=0;i<=12;i++){float t=(float)i/12,ang=t*3.14159265f;dl->PathLineTo({cx-ew+2*ew*t,cy-eh*sinf(ang)});}
        dl->PathStroke(dimCol,s*0.06f,0);
        // 下弧线
        dl->PathClear();
        for(int i=0;i<=12;i++){float t=(float)i/12,ang=t*3.14159265f;dl->PathLineTo({cx-ew+2*ew*t,cy+eh*sinf(ang)});}
        dl->PathStroke(dimCol,s*0.06f,0);
        // 划线
        dl->AddLine({cx-ew*0.9f,cy-eh*1.1f},{cx+ew*0.9f,cy+eh*1.1f},col,s*0.09f);
        break;}
    case EDI_Edit:{float a=s*0.55f;dl->AddLine({cx-a*0.6f,cy+a*0.6f},{cx+a*0.4f,cy-a*0.4f},col,s*0.11f);dl->AddTriangleFilled({cx+a*0.4f,cy-a*0.4f},{cx+a*0.7f,cy-a*0.1f},{cx+a*0.1f,cy+a*0.7f},col);break;}
    case EDI_FgColor:case EDI_BgColor:{
        float a=s*0.42f;
        // 加亮边框 — 主题派生 (alpha=0.5 → 128)
        dl->AddRect({cx-a,cy-a},{cx+a,cy+a},mpIconHi(128),0,s*0.06f,0);
        break;}
    case EDI_Adjust:{ // 三条滑块线 (调光调色)
        for(int i=0;i<3;i++){
            float y=cy-s*0.4f+i*s*0.4f;
            dl->AddLine({cx-s*0.55f,y},{cx+s*0.55f,y},col,s*0.07f);
            dl->AddCircleFilled({cx-s*0.15f+i*s*0.35f,y},s*0.1f,col,8);
        } break;}
    case EDI_Filter:{ // 漏斗形状 (滤镜)
        dl->AddLine({cx-s*0.55f,cy-s*0.45f},{cx+s*0.55f,cy-s*0.45f},col,s*0.08f);
        dl->AddLine({cx-s*0.55f,cy-s*0.45f},{cx-s*0.08f,cy+s*0.12f},col,s*0.08f);
        dl->AddLine({cx+s*0.55f,cy-s*0.45f},{cx+s*0.08f,cy+s*0.12f},col,s*0.08f);
        dl->AddLine({cx-s*0.08f,cy+s*0.12f},{cx-s*0.08f,cy+s*0.45f},col,s*0.08f);
        dl->AddLine({cx+s*0.08f,cy+s*0.12f},{cx+s*0.08f,cy+s*0.45f},col,s*0.08f);
        dl->AddLine({cx-s*0.08f,cy+s*0.45f},{cx+s*0.08f,cy+s*0.45f},col,s*0.08f);
        break;}
    case EDI_Canvas:{ // 画框 + 中心十字 (画布设置)
        dl->AddRect({cx-s*0.55f,cy-s*0.45f},{cx+s*0.55f,cy+s*0.45f},col,0,s*0.06f,0);
        dl->AddLine({cx,cy-s*0.2f},{cx,cy+s*0.2f},col,s*0.06f);
        dl->AddLine({cx-s*0.2f,cy},{cx+s*0.2f,cy},col,s*0.06f);
        break;}
    case EDI_AI:{ // 星星+火花 (AI编辑)
        dl->AddLine({cx,cy-s*0.45f},{cx,cy+s*0.45f},col,s*0.08f);
        dl->AddLine({cx-s*0.45f,cy},{cx+s*0.45f,cy},col,s*0.08f);
        for(int i=0;i<4;i++){float a0=i*3.14159265f*0.5f;dl->AddLine({cx,cy},{cx+cosf(a0)*s*0.45f,cy+sinf(a0)*s*0.45f},col,s*0.06f);} 
        break;}
    case EDI_Undo:{ // 左转弧形箭头
        float r=s*0.5f;dl->PathArcTo({cx+r*0.3f,cy},r,-2.4f,-0.7f,12);dl->PathStroke(col,s*0.1f,0);
        dl->AddTriangleFilled({cx-r,cy-r*0.2f},{cx-r*1.5f,cy+r*0.6f},{cx-r*0.5f,cy+r*0.6f},col);
        break;}
    case EDI_Redo:{ // 右转弧形箭头
        float r=s*0.5f;dl->PathArcTo({cx-r*0.3f,cy},r,0.7f,2.4f,12);dl->PathStroke(col,s*0.1f,0);
        dl->AddTriangleFilled({cx+r,cy-r*0.2f},{cx+r*1.5f,cy+r*0.6f},{cx+r*0.5f,cy+r*0.6f},col);
        break;}
    case EDI_PlaceText:{ // T + 向下箭头 (放置文字)
        dl->AddLine(P(5,6),P(19,6),col,tk*1.3f);dl->AddLine(P(12,6),P(12,14),col,tk*1.3f);
        dl->AddLine(P(9,17),P(12,21),col,tk);dl->AddLine(P(12,21),P(15,17),col,tk);break;}
    case EDI_LayerScale:{ // 滚轮缩放图层: 平行四边形 + 上下箭头
        float a=s*0.5f;
        float lw=s*0.09f;
        // 平行四边形(图层)
        float pY1=cy+a*0.15f, pY2=cy+a*0.6f;
        float pHalfW=a*0.55f;
        float pSkew=a*0.1f;
        dl->AddQuadFilled(
            {cx-pHalfW+pSkew,pY1},
            {cx+pHalfW+pSkew,pY1},
            {cx+pHalfW-pSkew,pY2},
            {cx-pHalfW-pSkew,pY2},col);
        // 上方上下双向箭头
        float aY=cy-a*0.25f;
        float aHalfH=a*0.5f;
        float ah=a*0.16f; // 箭头头
        // 垂直线
        dl->AddRectFilled({cx-lw*0.5f,aY-aHalfH},{cx+lw*0.5f,aY+aHalfH},col);
        // 上箭头头
        dl->AddTriangleFilled(
            {cx,aY-aHalfH},
            {cx-ah*0.7f,aY-aHalfH+ah},
            {cx+ah*0.7f,aY-aHalfH+ah},col);
        // 下箭头头
        dl->AddTriangleFilled(
            {cx,aY+aHalfH},
            {cx-ah*0.7f,aY+aHalfH-ah},
            {cx+ah*0.7f,aY+aHalfH-ah},col);
        break;}
    case EDI_SaveAs:{ // 另存为: 经典软盘图标
        float a=s*0.5f;
        // 主体: 外框
        dl->AddRect({cx-a,cy-a},{cx+a,cy+a},col,0,s*0.07f,0);
        // 上部金属滑片(矩形)
        float slY1=cy-a*0.15f, slY2=cy-a*0.7f;
        dl->AddRectFilled({cx-a*0.65f,slY2},{cx+a*0.65f,slY1},col);
        // 标签区(下部内框)
        float lbY1=cy+a*0.15f, lbY2=cy+a*0.8f;
        dl->AddRect({cx-a*0.6f,lbY1},{cx+a*0.6f,lbY2},col,0,s*0.05f,0);
        // 标签上的横线(文字模拟)
        dl->AddLine({cx-a*0.35f,cy+a*0.4f},{cx+a*0.35f,cy+a*0.4f},col,s*0.05f);
        dl->AddLine({cx-a*0.35f,cy+a*0.6f},{cx+a*0.35f,cy+a*0.6f},col,s*0.05f);
        break;}
    case EDI_Curve:{ // 线框工具: 曲线框 — 不对称纯贝塞尔曲线封闭框, 边有凸有凹, 非圆非椭圆, 充满按钮
        float s2=s*1.0f, tk2=s*0.09f;
        float u=s2*0.48f; // 放大: 控制点范围接近按钮边界
        // 6个不对称控制点 — 不用4角方形思维, 用不规则多点构成有机曲线框
        ImVec2 pts[6]={
            {cx-u*0.95f, cy-u*0.55f}, // 左中上
            {cx-u*0.15f, cy-u*0.98f}, // 上中偏左
            {cx+u*0.95f, cy-u*0.35f}, // 右上
            {cx+u*0.75f, cy+u*0.92f}, // 右下偏中
            {cx-u*0.25f, cy+u*0.88f}, // 下中偏左
            {cx-u*0.98f, cy+u*0.22f}, // 左中
        };
        // 贝塞尔控制点偏移 (每条边弯曲方向/幅度各异)
        ImVec2 ctrls[6]={
            {cx-u*0.75f, cy-u*1.02f}, // 边0控制点: 向外凸(左上方向)
            {cx+u*0.55f, cy-u*0.95f}, // 边1控制点: 向上偏右
            {cx+u*1.08f, cy+u*0.40f}, // 边2控制点: 向右凸
            {cx+u*0.35f, cy+u*1.10f}, // 边3控制点: 向下偏右
            {cx-u*0.72f, cy+u*0.62f}, // 边4控制点: 向左下凹
            {cx-u*0.55f, cy-u*0.38f}, // 边5控制点: 向左上凹
        };
        dl->PathClear();
        dl->PathLineTo(pts[0]);
        for(int i=0;i<6;i++){
            dl->PathBezierQuadraticCurveTo(ctrls[i], pts[(i+1)%6], 12);
        }
        dl->PathStroke(col, tk2, ImDrawFlags_Closed);
        break;}
    case EDI_Invert:{ // 反选: 外虚线方框 + 内实心填充方框
        float a=s*0.5f, tk2=s*0.08f;
        float dashLen=a*0.25f;
        // 外框: 虚线
        for(int side=0;side<4;side++){
            for(float t=0;t<1.f;t+=0.34f){
                float te=std::min(t+0.17f,1.f);
                ImVec2 p0,p1;
                if(side==0){p0={cx-a+a*2*t,cy-a};p1={cx-a+a*2*te,cy-a};}
                else if(side==1){p0={cx+a,cy-a+a*2*t};p1={cx+a,cy-a+a*2*te};}
                else if(side==2){p0={cx+a-a*2*t,cy+a};p1={cx+a-a*2*te,cy+a};}
                else{p0={cx-a,cy+a-a*2*t};p1={cx-a,cy+a-a*2*te};}
                dl->AddLine(p0,p1,col,tk2);
            }
        }
        // 内框: 实心
        float ia=a*0.35f;
        dl->AddRectFilled({cx-ia,cy-ia},{cx+ia,cy+ia},col);
        break;}
    case EDI_Lock:{ // 锁定: 闭合挂锁
        float a=s*0.42f;
        // 锁体: 圆角矩形(下半)
        dl->AddRectFilled({cx-a*0.7f,cy},{cx+a*0.7f,cy+a*0.85f},col,2.f);
        // 锁环: 上方半圆弧 (闭合)
        dl->PathClear();
        dl->PathArcTo({cx,cy},a*0.7f,3.14159265f,2.f*3.14159265f,10);
        dl->PathStroke(col, s*0.11f, 0);
        break;}
    case EDI_Unlock:{ // 解锁: 开口挂锁(锁环倾斜开口)
        float a=s*0.42f;
        // 锁体: 圆角矩形(下半)
        dl->AddRectFilled({cx-a*0.7f,cy},{cx+a*0.7f,cy+a*0.85f},col,2.f);
        // 锁环: 上方3/4圆弧(右侧开口)
        dl->PathClear();
        dl->PathArcTo({cx+a*0.3f,cy-a*0.1f},a*0.6f,-0.5f,3.14159265f+0.5f,10);
        dl->PathStroke(col, s*0.11f, 0);
        break;}
    case EDI_FlipH:{ // 水平翻转: 左右箭头
        float a=s*0.45f, tk=s*0.08f;
        float ay=s*0.12f; // 箭头大小
        // 水平线
        dl->AddLine({cx-a,cy},{cx+a,cy},col,tk);
        // 左箭头
        dl->AddLine({cx-a,cy},{cx-a+ay,cy-ay},col,tk);
        dl->AddLine({cx-a,cy},{cx-a+ay,cy+ay},col,tk);
        // 右箭头
        dl->AddLine({cx+a,cy},{cx+a-ay,cy-ay},col,tk);
        dl->AddLine({cx+a,cy},{cx+a-ay,cy+ay},col,tk);
        break;}
    case EDI_FlipV:{ // 垂直翻转: 上下箭头
        float a=s*0.45f, tk=s*0.08f;
        float ay=s*0.12f;
        // 垂直线
        dl->AddLine({cx,cy-a},{cx,cy+a},col,tk);
        // 上箭头
        dl->AddLine({cx,cy-a},{cx-ay,cy-a+ay},col,tk);
        dl->AddLine({cx,cy-a},{cx+ay,cy-a+ay},col,tk);
        // 下箭头
        dl->AddLine({cx,cy+a},{cx-ay,cy+a-ay},col,tk);
        dl->AddLine({cx,cy+a},{cx+ay,cy+a-ay},col,tk);
        break;}
    case EDI_LinkOff:{ // 链接(未选中): 上下双椭圆, 上椭圆顶部大开口(开口弦宽=上椭圆宽一半); 宽不变高压扁30%, 重叠减半
        float tk2=s*0.07f;
        // 下方椭圆(闭合, 稍宽): 中心cy+0.237s, rx 0.189s, ry 0.266s
        dl->PathClear();
        for(int k=0;k<20;k++){float a=k*2.f*3.14159265f/20;
            dl->PathLineTo({cx+cosf(a)*s*0.189f,cy+s*0.237f+sinf(a)*s*0.266f});}
        dl->PathStroke(col,tk2,ImDrawFlags_Closed);
        // 上方椭圆(更高瘦, 顶部开口): 中心cy-0.218s, rx 0.163s, ry 0.284s, 半开口角30°
        float gap=0.5236f; // 半开口角(rad), 开口弦长=2*rx*sin(30°)=rx → 弦宽=椭圆宽一半
        dl->PathClear();
        for(int k=0;k<=18;k++){
            float a=-1.5707963f+gap+(6.2831853f-2.f*gap)*k/18;
            dl->PathLineTo({cx+cosf(a)*s*0.163f,cy-s*0.218f+sinf(a)*s*0.284f});}
        dl->PathStroke(col,tk2,0);
        break;}
    case EDI_LinkOn:{ // 链接(已选中): 上下双椭圆均闭合
        float tk2=s*0.07f;
        dl->PathClear();
        for(int k=0;k<20;k++){float a=k*2.f*3.14159265f/20;
            dl->PathLineTo({cx+cosf(a)*s*0.189f,cy+s*0.237f+sinf(a)*s*0.266f});}
        dl->PathStroke(col,tk2,ImDrawFlags_Closed);
        dl->PathClear();
        for(int k=0;k<20;k++){float a=k*2.f*3.14159265f/20;
            dl->PathLineTo({cx+cosf(a)*s*0.163f,cy-s*0.218f+sinf(a)*s*0.284f});}
        dl->PathStroke(col,tk2,ImDrawFlags_Closed);
        break;}
    case EDI_PageExpand:   // (#2955) 页折叠: 右指三角
        dl->AddTriangleFilled(P(8,5),P(8,19),P(19,12),col);
        break;
    case EDI_PageCollapse: // (#2955) 页展开: 下指三角
        dl->AddTriangleFilled(P(5,8),P(19,8),P(12,19),col);
        break;
    }
}
// 右键功能分配: 默认线框(Curve), 可通过右键点击工具按钮切换
static Tool s_rightClickTool = Tool::Curve;
// 右键功能是否为编辑工具(非Curve): 用于通知input_handler不要弹出右键菜单/
// 不要启动overlay曲线绘制链
// (#2878统一链) 矢量图勾选+画笔工具: 右键=**矢量图线框**(背景色矢量笔画实时
// 渲染链, 收尾按线框口径终化为闭合曲线#2895) — 同样算编辑工具(旁路input_handler
// overlay贝塞尔线框链, 风主令#14489: 两键笔迹必须完全一致)
// 右键功能是否为编辑工具(非Curve): 用于通知input_handler不要弹出右键菜单/
// 不要启动overlay曲线绘制链
// (#2878统一链) 矢量图勾选+画笔工具: 右键=**矢量图线框**(背景色矢量笔画实时
// 渲染链, 收尾按线框口径终化为闭合曲线#2895, Ctrl起笔=矩形#2895/#14685) —
// 同样算编辑工具(旁路input_handler overlay贝塞尔线框链, 风主令#14489:
// 两键笔迹必须完全一致)
bool editorRightClickIsEditTool(){
    if(s_rightClickTool != Tool::Curve) return true;
    if(!isEditorActive()) return false;
    auto&ctx=editorCtx();
    return ctx.brush.vectorMode && ctx.currentTool==Tool::Brush;
}

// (#2759/#13506) 原 editorCurveBelongsToActiveLayer 已删除:
// 未选中的线框图层控制点同样可直接拖拽编辑(见input_handler锚点拖拽),
// 不再需要"属于选中层"判定。

// (#14715风主令) 悬停曲线属于矢量图线框图层(控制点hover提示分写:
// 矢量图版尾部含"Ctrl+滚轮调节压力, 按住Shift微调"指引, 普通线框版不变)
bool editorHoverCurveIsVector(){
    if(!isEditorActive())return false;
    if(g_overlay.hoverCurveIdx<0)return false;
    int li=-1,ci=-1;
    if(!hoveredCurveTarget(g_overlay.hoverCurveIdx,li,ci))return false;
    if(li<0||li>=(int)editorCtx().layers.size())return false;
    Layer*l=editorCtx().layers[li].get();
    return l&&l->isCurveLayer&&l->isVectorLayer;
}

// (#2759/#13520) 选中集同时含线框图层与可变形像素图层
// (非蒙版/非锁定 — 与Ctrl像素变形warp的目标判定同口径):
// 控制点hover提示尾部显示"Ctrl像素联动"操作指引
bool editorCurvePixelLinkSelected(){
    if(!isEditorActive())return false;
    auto&ctx=editorCtx();
    bool hasCurve=false,hasPixel=false;
    for(int i:ctx.getSelectedIndices()){
        if(i<0||i>=(int)ctx.layers.size())continue;
        Layer*l=ctx.layers[i].get();
        if(!l)continue;
        if(l->isCurveLayer)hasCurve=true;
        else if(!l->isMaskLayer&&!l->locked)hasPixel=true;
    }
    return hasCurve&&hasPixel;
}
static const char* getToolName(Tool t){
    switch(t){
    case Tool::Brush:return "画笔";case Tool::Eraser:return "橡皮擦";
    case Tool::Fill:return "填充";case Tool::Gradient:return "渐变填充";   // (#2820/#14020)
    case Tool::Text:return "文本";case Tool::Eyedropper:return "取色器";
    case Tool::SelectMagic:return "魔术棒";case Tool::Move:return "左键移动/滚轮缩放图层";
    case Tool::Hand:return "平移";case Tool::Curve:return "线框";
    default:return "无";
    }
}

// ── 带微调箭头的滑动条 ── 控件本体在 ui_slider.cpp 统一实现(#2679)
// 文件级函数: 标签在滑动条后面(同行), 所有滑动条使用统一label宽度保证对齐
static float s_sliderLabelW = 0.f; // 动态计算的统一label宽度

// 滑条行 (统一实现 uisl): < > 微调按钮 + 滑条 + 右侧标签(列宽按s_sliderLabelW对齐)
// 步进对齐10幂, 调节值归整为步进倍数; id作PushID键, label为显示文本
static bool sliderRow(const char*id,float*v,float mn,float mx,const char* label){
    uisl::Opts o;
    o.shown=label;
    o.useItemWidth=false;
    o.labelW=s_sliderLabelW>0?s_sliderLabelW:-1.f;
    o.labelPad=8.f;
    return uisl::sliderFloat(id,v,mn,mx,o);
}
static bool sliderIntRow(const char*id,int*v,int mn,int mx,const char* label){
    uisl::Opts o;
    o.shown=label;
    o.useItemWidth=false;
    o.labelW=s_sliderLabelW>0?s_sliderLabelW:-1.f;
    o.labelPad=8.f;
    return uisl::sliderInt(id,v,mn,mx,o);
}
// 下拉框行 (统一实现 uisl::comboInt, #14295): < > 微调按钮 + 下拉框 + 右侧标签
// (标签列宽与其他滑条对齐); items[i]=第i项显示名(仅当帧使用), v=选中下标。
static bool comboRow(const char*id,int*v,const char* const* items,int count,
                     const char* label,uisl::Result* res=nullptr,
                     const uisl::Opts* extra=nullptr){
    uisl::Opts o;
    if(extra)o=*extra;
    o.shown=label;
    o.useItemWidth=false;
    o.labelW=s_sliderLabelW>0?s_sliderLabelW:-1.f;
    o.labelPad=8.f;
    return uisl::comboInt(id,v,items,count,o,res);
}
// (#3046) 数字输入行: 数字框 + 右侧标签(与sliderRow/comboRow标签列宽对齐);
// offset偏移X/Y等可直输参数用(步进1, Shift快进10)。
static bool uiNumInputRow(const char* id, const char* label, float* v, const char* fmt) {
    float actual = ImGui::CalcTextSize(label).x;
    float lblW = (s_sliderLabelW > 0 ? std::max(s_sliderLabelW, actual) : actual)
                 + ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - lblW);
    bool changed = ImGui::InputFloat(id, v, 1.0f, 10.0f, fmt,
                                     ImGuiInputTextFlags_CharsNoBlank);
    ImGui::SameLine();
    ImGui::TextUnformatted(label);
    return changed;
}

// ── (#2947) 文本图层 UI 辅助 ────────────────────────────────────────────────
// 颜色行: 左弹出调色板色块 + 右侧标签(与 sliderRow 同列宽对齐); 回写 uint8 RGBA
static bool uiColorRow(const char* id, const char* label, uint8_t col[4]) {
    float f[4] = {col[0] / 255.f, col[1] / 255.f, col[2] / 255.f, col[3] / 255.f};
    // 预留=max(统一列宽,实际文本宽)+SameLine间距: 长译文超过统一列宽时若不补足
    // 预留, 行总宽超出内容区会撑宽 AlwaysAutoResize 面板形成每帧膨胀反馈环
    float actual = ImGui::CalcTextSize(label).x;
    float lblW = (s_sliderLabelW > 0 ? std::max(s_sliderLabelW, actual) : actual)
                 + ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - lblW);
    bool changed = ColorPopupButton4(id, f, label);
    ImGui::SameLine();
    ImGui::TextUnformatted(label);
    if (changed) for (int i = 0; i < 4; i++) col[i] = (uint8_t)(f[i] * 255.f + 0.5f);
    return changed;
}

// (#2951) 编辑链路的 fontPath 惰性补齐(定义见下方直通实现区)
static void resolveItemFontPath(fccedit::TextItem& it);

// 整层重排 + 重烘焙像素缓存(画布尺寸 RGBA8; 阴影/加边 CPU 合成)
static void rebakeTextLayer(Layer* l) {
    auto& ctx = editorCtx();
    if (!l || !l->isTextLayer || ctx.canvasW <= 0 || ctx.canvasH <= 0) return;
    if (l->w != ctx.canvasW || l->h != ctx.canvasH) { l->w = ctx.canvasW; l->h = ctx.canvasH; }
    l->pixels.resize((size_t)ctx.canvasW * ctx.canvasH * 4);
    // (#15112 stratum) fontPath 对每项惰性补齐(烘焙/写回链路统一入口; 未编辑判定
    // 不受 fontPath 影响)
    for (auto& it : l->textItems) resolveItemFontPath(it);
    const int page = l->page >= 0 ? l->page : ctx.pdfEditPage;
    editor::editorTextBgSync(page, editor::editorPageBgWant(page));
    // (#15112) 烘焙集=残底−该层 stratum keep: 未编辑项由分层像素(PDFium 同源)
    // 承载不烘焙(防双叠); 项编辑使 keep 缩小 → 每帧 sync 自动重请求 stratum。
    const std::vector<int> bs = editor::editorTextBakeApplied(page, *l);
    fccedit::bakeTextItems(l->textItems, l->pixels.data(), ctx.canvasW, ctx.canvasH,
                           bs.empty() ? nullptr : &bs);
    l->texDirty = true;
    l->markFullChange();
    // (#2951) 烘焙结果即新纹理内容: 显式置场景脏区(不依赖渲染循环的 texDirty
    // 分支——图层面板缩略图可能抢先上传), 保证键入立即上屏
    ctx.markSceneDirtyFull();
    ctx.compositeDirty = true;
}

// 文本框画布像素矩形(命中/绘制用); 归一化 w/h 缺失时按字号与行数估算
static void textItemRectPx(const EditorContext& ctx, const fccedit::TextItem& it,
                           float& x, float& y, float& w, float& h) {
    x = it.x * ctx.canvasW;
    y = it.y * ctx.canvasH;
    float fs = std::max(1.f, it.fontSizePx);
    int lines = (int)std::count(it.text.begin(), it.text.end(), '\n') + 1;
    if (!it.lines.empty()) lines = (int)it.lines.size();
    w = (it.w > 0.f) ? it.w * ctx.canvasW : 0.f;
    h = (it.h > 0.f) ? it.h * ctx.canvasH : lines * fs * 1.25f;
    if (w <= 0.f) {   // UTF-8 码点 × 0.65em 估宽(ASCII≈0.5em, CJK≈1em)
        int cp = 0;
        for (size_t i = 0; i < it.text.size();) {
            unsigned c = (unsigned char)it.text[i];
            i += (c < 0x80) ? 1 : (c < 0xC0) ? 2 : (c < 0xE0) ? 3 : 4;
            cp++;
        }
        w = std::max(fs, cp * fs * 0.65f);
    }
    if (h <= 0.f) h = fs * 1.25f;
}

// 命中结果: inside=落在框内, edges=贴边句柄位(L1|R2|T4|B8)
struct TextHitInfo { bool inside = false; int edges = 0; float x = 0, y = 0, w = 0, h = 0; };
static TextHitInfo textItemHitTest(const EditorContext& ctx, const fccedit::TextItem& it,
                                   float cx, float cy, float tol) {
    TextHitInfo r;
    textItemRectPx(ctx, it, r.x, r.y, r.w, r.h);
    if (cx < r.x - tol || cx > r.x + r.w + tol || cy < r.y - tol || cy > r.y + r.h + tol) {
        r.inside = false; return r;
    }
    r.inside = true;
    if (std::abs(cx - r.x) <= tol) r.edges |= 1;
    if (std::abs(cx - (r.x + r.w)) <= tol) r.edges |= 2;
    if (std::abs(cy - r.y) <= tol) r.edges |= 4;
    if (std::abs(cy - (r.y + r.h)) <= tol) r.edges |= 8;
    return r;
}

// 文本层/文本框命中(顶 z 优先): outLayer/outItem 为下标
// (#2951) 页归属文档只显示当前归宿页 → 命中检测同样只认显示页文本层
// (旧版全页扫描: P72 层归一化坐标先命中 P1 点击位置, focus 落到不可见层
// = "点击响应混乱/按键无响应"根因之一)
static bool textHitAny(const EditorContext& ctx, float cx, float cy, float tol,
                       int& outLayer, int& outItem) {
    outLayer = -1; outItem = -1;
    for (int li = (int)ctx.layers.size() - 1; li >= 0; li--) {
        const Layer* l = ctx.layers[li].get();
        if (!l || !l->isTextLayer) continue;
        if (ctx.pageMode() && l->page != ctx.currentEditPage()) continue;
        for (int ii = (int)l->textItems.size() - 1; ii >= 0; ii--) {
            if (textItemHitTest(ctx, l->textItems[ii], cx, cy, tol).inside) {
                outLayer = li; outItem = ii; return true;
            }
        }
    }
    return false;
}

// 新建文本图层(画布尺寸透明像素; addLayer 已按当前归宿页命名/入栈)
static Layer* newTextLayer(EditorContext& ctx) {
    Layer* l = ctx.addLayer(ctx.uniqueLayerName(_("文本图层")), ctx.canvasW, ctx.canvasH);
    if (!l) return nullptr;
    l->isTextLayer = true;
    l->pixels.assign((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
    l->texDirty = true;
    l->markFullChange();
    return l;
}

// 按当前面板参数在画布位置新建文本框(未编辑判定不适用: 无 srcRuns)
static int newTextItem(EditorContext& ctx, Layer* l, float cx, float cy) {
    fccedit::TextItem it;
    float fs = std::clamp(ctx.textParams.fontSize, 1.f, 2000.f);
    it.fontSizePx = fs;
    it.italic = ctx.textParams.italic; it.bold = ctx.textParams.bold;
    it.weight = ctx.textParams.weight;
    memcpy(it.color, ctx.brush.color, 4);   // (#3011) 填充色=前景色(颜色按钮已删除)
    memcpy(it.shadowColor, ctx.textParams.shadowColor, 4);
    memcpy(it.outlineColor, ctx.textParams.outlineColor, 4);
    it.shadowAngleDeg = ctx.textParams.shadowAngleDeg;
    it.shadowDistPx = ctx.textParams.shadowDistPx;
    it.outlineWidthPx = ctx.textParams.outlineWidthPx;
    it.letterSpacingPx = ctx.textParams.letterSpacingPx;   // (#2983-R5) 排版参数继承
    it.lineHeightMul = ctx.textParams.lineHeightMul;
    it.wrapMode = ctx.textParams.wrapMode;
    it.textAlign = ctx.textParams.textAlign;
    it.fontFamily = ctx.textParams.fontFamily;
    it.fontPath.clear();
    it.fontFace = 0;
    // (#2983) FT 权威解析(注册表键名+face 校验), 不直取 g_fontFamilies 条目
    const fccedit::FontFaceRef r =
        fccedit::ftResolveFontFace(it.fontFamily, it.bold ? 700 : it.weight, it.italic != 0);
    if (!r.path.empty()) { it.fontPath = r.path; it.fontFace = r.index; }
    it.text = _("新文本");
    // 初始框: 左上=鼠标, 宽=文本估算, 高=一行(行距倍数口径)
    float w = std::max(fs * 3.f, (float)it.text.size() * fs * 0.7f);
    it.x = cx / ctx.canvasW; it.y = cy / ctx.canvasH;
    it.w = w / ctx.canvasW;  it.h = (fs * it.lineHeightMul) / ctx.canvasH;
    l->textItems.push_back(std::move(it));
    return (int)l->textItems.size() - 1;
}

// 面板参数 ← 文本项(需求⑥: 点击已有文本框→参数同步到"文本"标签页; UI/RPC 共用)
static void textParamsFromItem(EditorContext& ctx, const fccedit::TextItem& t) {
    ctx.textParams.fontSize = t.fontSizePx;
    ctx.textParams.fontFamily = t.fontFamily;
    ctx.textParams.italic = t.italic; ctx.textParams.bold = t.bold;
    ctx.textParams.weight = t.weight;
    ctx.textParams.shadowAngleDeg = t.shadowAngleDeg;
    ctx.textParams.shadowDistPx = t.shadowDistPx;
    memcpy(ctx.textParams.shadowColor, t.shadowColor, 4);
    ctx.textParams.outlineWidthPx = t.outlineWidthPx;
    memcpy(ctx.textParams.outlineColor, t.outlineColor, 4);
    ctx.textParams.letterSpacingPx = t.letterSpacingPx;    // (#2983-R5) 排版参数同步
    ctx.textParams.lineHeightMul = t.lineHeightMul;
    ctx.textParams.wrapMode = t.wrapMode;
    ctx.textParams.textAlign = t.textAlign;
}

// ---- (#2947) UI/RPC 共用入口(editor_ui.h) ----
void editorTextRebakeLayer(Layer* l) { rebakeTextLayer(l); }

bool editorTextFocusItem(int layer, int item) {
    auto& ctx = editorCtx();
    if (!isEditorActive() || layer < 0 || layer >= (int)ctx.layers.size()) return false;
    Layer* l = ctx.layers[layer].get();
    if (!l || !l->isTextLayer || item < 0 || item >= (int)l->textItems.size()) return false;
    textParamsFromItem(ctx, l->textItems[item]);
    ctx.textParams.focusLayer = layer;
    ctx.textParams.focusItem = item;
    if (!l->locked) { ctx.activeLayerIdx = layer; ctx.multiSelectIndices.clear(); }
    return true;
}

bool editorTextCreateItem(float cx, float cy, int& outLayer, int& outItem) {
    auto& ctx = editorCtx();
    outLayer = -1; outItem = -1;
    if (!isEditorActive() || ctx.canvasW <= 0 || ctx.canvasH <= 0) return false;
    Layer* tl = nullptr; int tli = -1;
    bool newLayer = false; std::string layerName; int layerPage = -1;   // (#2952 R8) 结构步参数
    for (int idx : ctx.getSelectedIndices()) {
        if (idx < 0 || idx >= (int)ctx.layers.size()) continue;
        Layer* sl = ctx.layers[idx].get();
        if (sl && sl->isTextLayer && !sl->locked) { tl = sl; tli = idx; break; }
    }
    if (!tl) {
        tl = newTextLayer(ctx);
        if (!tl) return false;
        // 按指针定位新层真实索引(#2950同修: size()-1/active 在页组插入语义下不可靠)
        tli = -1;
        for (int k = 0; k < (int)ctx.layers.size(); k++)
            if (ctx.layers[k].get() == tl) { tli = k; break; }
        if (tli < 0) return false;
        ctx.multiSelectIndices.clear();
        newLayer = true;
        layerName = layerNameStripPage(tl->name);
        layerPage = tl->page;
    }
    outItem = newTextItem(ctx, tl, cx, cy);
    outLayer = tli;
    rebakeTextLayer(tl);
    ctx.textParams.focusLayer = tli; ctx.textParams.focusItem = outItem;
    // (#2952 R8) 新建项/新建文本层 = 结构增量步(undo 恢复=删项/删层), 不拍像素
    if (tl->histId) {
        TextOpRec op;
        op.layerHistId = tl->histId;
        op.item = outItem;
        op.newState = tl->textItems[outItem];
        if (newLayer) { op.newLayer = true; op.layerName = layerName; op.layerPage = layerPage; }
        else op.isNew = true;
        pushTextHistory(op);
    } else {
        pushHistorySnapshot();   // 无 histId(异常态): 兜底快照
    }
    ctx.markDirty(); g_viewer.needsUpdate = true;
    return true;
}

// ============================================================================
// (#2951) 文本编辑键入直通 — 最简架构(前两方案失败复盘后定案):
// imgui 后端已把 WM_CHAR/IME 整理进 io.InputQueueCharacters, 每帧在文本工具
// case 里读它 = 零消息拦截零新窗口(闪烁根源消灭)。文字显示始终走 GDI 烘焙
// (rebakeTextLayer→bakeTextItems, 烘焙=最终渲染效果=真所见即所得); 键入即改
// TextItem.text 即重烘焙; 光标=画布上 drawlist 闪烁竖线(唯一新增绘制)。
// ============================================================================

// 光标会话: 焦点文本框内的 UTF-8 字节偏移(焦点切换时重置到文本末尾)
struct TxCaret {
    int layer = -1, item = -1;    // 焦点快照(与 textParams.focus 一致时有效)
    int bytePos = 0;              // UTF-8 字节偏移(0..text.size())
    int anchor = -1;              // (#3285) 选区锚点(-1=无选区; Shift+方向键/Ctrl+A 置位)
    float sx = 0, sy = 0;         // (#2952 R5) 光标屏幕坐标(每帧绘制时缓存, IME 候选窗用)
    bool posValid = false;
};
static TxCaret s_txc;
// (#2952 R8) 本次编辑会话起点(coalesce 首次入栈的 oldState; 焦点切换时重置)
static fccedit::TextItem s_txOpBase;
static bool s_txOpOpen = false;

// (#2952 R7) 帧末工具覆盖请求: tick 在 switch 内改 currentTool 会被函数末尾
// "恢复 actualTool"(右键映射语义)撤销 → 显式登记, 末尾优先生效一次后清除。
// (-1=无请求)
static int s_txToolAfterFrame = -1;

// (#2952 R5) 画布文本直编 IME 开关: 仅状态跃迁/位置跟随驱动 platform_win32,
// 不逐帧强写关闭态(防覆盖 imgui InputText 自身的 IME 启用)
static bool s_imeTextEditOn = false;
static void imeTextEditSet(bool on, float x = 0.f, float y = 0.f) {
#ifdef _WIN32
    if (!on && !s_imeTextEditOn) return;
    s_imeTextEditOn = on;
    fccImeFollowTextEdit(on, x, y);
#else
    (void)on; (void)x; (void)y;
#endif
}

// UTF-8 前向字符字节宽度(非法序列按 1 前进)
static int utf8CharLen(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}
// 字节偏移 → 前一字符起点(行首 clamp)
static int utf8PrevChar(const std::string& s, int pos) {
    if (pos <= 0) return 0;
    int p = pos - 1;
    while (p > 0 && (unsigned char)s[p] >= 0x80 && (unsigned char)s[p] < 0xC0) p--;
    return p;
}
// UTF-32 → UTF-8 追加(标准公式, 全码点直编; astral 4字节如 U+1F600→F0 9F 98 80)
// (#3286修) 旧实现先 cp-=0x10000 再用全码点公式 → 输出非法过长序列
// (U+1F600→F0 8F 98 80)→IME emoji 上屏即乱码(渲染解码成替换符/空块)
static void utf32ToUtf8(unsigned cp, std::string& out) {
    if (cp >= 0x10000 && cp < 0x110000) {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 63));
        out += (char)(0x80 | ((cp >> 6) & 63));
        out += (char)(0x80 | (cp & 63));
    } else if (cp >= 0x800) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 63));
        out += (char)(0x80 | (cp & 63));
    } else if (cp >= 0x80) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 63));
    } else out += (char)cp;
}

// (#2951/#2983) TextItem.fontPath/fontFace 解析(编辑链路调用):
// ① 已有 fontPath 先过 FT 校验(洗掉历史工程携带的 GDI 毒数据: 剥头错位/
//   字面错配), 可用直接保留
// ② ftResolveFontFace: 注册表键名 → 字体文件 + TTC 字面序号, FT 权威校验
//   (family_name + 粗体位) — GDI 家族匹配路径全面废除(实测 GDI 把
//   "Microsoft YaHei"+FW_NORMAL 错配到 msyhbd.ttc Bold 字面, 其 GetFontData
//   还是剥 TTC 头的错位数据 → FT 加载必败 → 烘焙静默回退 GDI 光栅 Bold
//   字形 = "编辑后非粗体变粗体"根因)
// ③ 失败留空(gsInit 的 FT 解析/GDI 兜底链接管)。fontPath/fontFace 不参与
// 量化签名(#2983), 故可对全部项惰性补齐。
static void resolveItemFontPath(fccedit::TextItem& it) {
    if (!it.fontPath.empty() &&
        fccedit::fontPathUsable(it.fontPath, it.fontFace, it.fontFamily,
                                it.bold ? 700 : it.weight, it.italic != 0))
        return;   // 既有路径有效(FT 加载+family+粗体位一致)
    it.fontPath.clear();
    it.fontFace = 0;
    if (it.fontFamily.empty()) return;   // 无家族名: 交 gsInit 兜底链
    const fccedit::FontFaceRef r =
        fccedit::ftResolveFontFace(it.fontFamily, it.bold ? 700 : it.weight, it.italic != 0);
    if (!r.path.empty()) {
        it.fontPath = r.path;
        it.fontFace = r.index;
    }
}

// (#2952 R8) 编辑步入文本增量栈(同项连续编辑由 HistoryManager coalesce 并入一步;
// 取代旧 txSnapThrottled 全层像素快照)
static void txPushEditOp(int layerIdx, int itemIdx, const fccedit::TextItem& before,
                         const fccedit::TextItem& after) {
    auto& ctx = editorCtx();
    if (layerIdx < 0 || layerIdx >= (int)ctx.layers.size()) return;
    const uint32_t hid = ctx.layers[layerIdx]->histId;
    if (!hid) return;
    TextOpRec op;
    op.layerHistId = hid;
    op.item = itemIdx;
    op.oldState = before;
    op.newState = after;
    pushTextHistory(op);
}

// (#2952 R2) 排版行 → it.text 字节起点(排版按序切分不丢字符, 顺序定位可还原)
static int txLineByteStart(const std::string& text, const std::string& lineText, size_t from) {
    if (lineText.empty()) return (int)from;          // 显式换行产生的空行
    size_t p = text.find(lineText, from);
    return p == std::string::npos ? (int)from : (int)p;
}

// (#2952 R2 风主断言) 点击文本框 → 光标定位在鼠标处文字之后: 取最近行, 行内逐
// 字符 GDI 前缀测宽, 选右缘最接近点击点的字符边界。同时锚定 caret 会话到新焦点
// 项, 防 tick 的"焦点切换重置到末尾"覆盖本定位。
static void txCaretFromClick(const EditorContext& ctx, const fccedit::TextItem& it,
                             float cx, float cy) {
    fccedit::TextItem tmp = it;
    fccedit::layoutTextItem(tmp, ctx.canvasW, ctx.canvasH);
    if (tmp.lines.empty()) { s_txc.bytePos = (int)it.text.size(); return; }
    int hit = 0; float bestD = 1e30f;
    for (int li = 0; li < (int)tmp.lines.size(); li++) {
        float d = std::abs(cy - tmp.lines[li].y);   // 最近行(基线距离)
        if (d < bestD) { bestD = d; hit = li; }
    }
    int lineByte = 0; size_t cursor = 0;
    for (int li = 0; li <= hit; li++) {
        const std::string& lt = tmp.lines[li].text;
        if (lt.empty()) { lineByte = (int)cursor; cursor += 1; continue; }   // 跳 \n
        size_t p = txLineByteStart(it.text, lt, cursor);
        lineByte = (int)p;
        cursor = p + lt.size();
    }
    const fccedit::TextLine& ln = tmp.lines[hit];
    int posAfter = lineByte;                        // 点击在行首之前 → 行首
    if (cx >= ln.x) {
        float bestEdgeD = 1e30f;
        for (size_t i = 0; i < ln.text.size();) {
            int clen = utf8CharLen((unsigned char)ln.text[i]);
            float right = ln.x + fccedit::textItemMeasureWidth(tmp, ln.text.substr(0, i + clen));
            float d = std::abs(cx - right);
            if (d < bestEdgeD) { bestEdgeD = d; posAfter = lineByte + (int)(i + clen); }
            i += clen;
        }
    }
    s_txc.bytePos = std::clamp(posAfter, 0, (int)it.text.size());
}

// (#2952 R3/R5 见 editor.h) 画布文本直编态: Text 工具 + 焦点项有效 + imgui 未持键盘
bool editorTextEditingActive() {
    if (!isEditorActive()) return false;
    auto& ctx = editorCtx();
    if (ctx.currentTool != Tool::Text || !ctx.focusTextItem()) return false;
    Layer* fl = ctx.layers[ctx.textParams.focusLayer].get();
    if (!fl || fl->locked) return false;
    ImGuiIO& io = ImGui::GetIO();
    return !io.WantTextInput && !io.WantCaptureKeyboard;
}

// (#2952 R5) 光标屏幕坐标缓存(editorTextDrawCaret 每帧写入; IME 候选窗定位)
bool editorTextCaretScreenPos(float& x, float& y) {
    if (!s_txc.posValid) return false;
    x = s_txc.sx; y = s_txc.sy;
    return true;
}

// (#2952 验收观测) 光标字节偏移/屏幕位 + IME 态(editor.info 断言面)
void editorTextDebugState(int& bytePos, float& sx, float& sy, bool& imeOn) {
    bytePos = s_txc.posValid ? s_txc.bytePos : -1;
    sx = s_txc.sx; sy = s_txc.sy;
    imeOn = s_imeTextEditOn;
}

// (#2952) 键入直通: 焦点文本框有效时消费 io.InputQueueCharacters + 导航键
// → 改 TextItem.text → rebakeTextLayer(烘焙上屏)。Tool::Text case 每帧调用
// (拖拽进行中不调, 与鼠标操作互斥)。io.WantTextInput=true(imgui 文本控件持
// 有键盘焦点, 如保存路径框/图层行内改名)时让路 — 字符与 Backspace 归它。
void editorTextInputTick(EditorContext& ctx) {
    fccedit::TextItem* fi = ctx.focusTextItem();
    if (!fi || ctx.textParams.focusLayer < 0 ||
        ctx.textParams.focusLayer >= (int)ctx.layers.size()) {
        s_txc.layer = s_txc.item = -1;
        s_txc.posValid = false;
        s_txc.anchor = -1;   // (#3285) 清选区
        s_txOpOpen = false;
        imeTextEditSet(false);   // (#2952 R5) 无焦点: IME 恢复关闭态
        return;
    }
    Layer* fl = ctx.layers[ctx.textParams.focusLayer].get();
    if (!fl || fl->locked) return;
    // 焦点切换 → 光标重置到文本末尾 + 编辑会话基线重置(R8 首步入栈 oldState)
    if (s_txc.layer != ctx.textParams.focusLayer ||
        s_txc.item != ctx.textParams.focusItem) {
        s_txc.layer = ctx.textParams.focusLayer;
        s_txc.item = ctx.textParams.focusItem;
        s_txc.bytePos = (int)fi->text.size();
        s_txc.anchor = -1;   // (#3285) 焦点切换清选区
        s_txOpBase = *fi;
        s_txOpOpen = false;
    }
    ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput) return;   // imgui 文本控件优先(字符/退格归它)
    std::string& txt = fi->text;
    s_txc.bytePos = std::clamp(s_txc.bytePos, 0, (int)txt.size());
    // (#2952 R7) Esc 语义: 未修改的"新文本"项(srcRuns 空 + 文本=新建默认) →
    // 删除该项并弹出其新建历史步(不留痕); 已有文本项 → 切回平移工具(退出文本
    // 模式)。全局 keybind 让路见 input_handler processKeyboard(直编态守卫)。
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        if (fi->srcRuns.empty() && fi->text == _("新文本")) {
            const int li = ctx.textParams.focusLayer, ii = ctx.textParams.focusItem;
            const uint32_t hid = fl->histId;
            fl->textItems.erase(fl->textItems.begin() + ii);
            ctx.textParams.focusLayer = -1;
            ctx.textParams.focusItem = -1;
            s_txc.layer = s_txc.item = -1;
            s_txc.posValid = false;
            s_txc.anchor = -1;   // (#3285) 清选区
            imeTextEditSet(false);   // (#2952 R5) 退出编辑焦点: IME 关闭
            popTextHistory(hid, ii);   // 新建步一并撤销(未编辑新项=从未发生)
            rebakeTextLayer(fl);
            ctx.markDirty(); g_viewer.needsUpdate = true;
        } else {
            ctx.currentTool = Tool::Hand;   // 退出文本模式(平移)
            s_txToolAfterFrame = (int)Tool::Hand;   // (#2952 R7) 防帧末 actualTool 恢复撤销
            ctx.textParams.focusLayer = -1;
            ctx.textParams.focusItem = -1;
            s_txc.layer = s_txc.item = -1;
            s_txc.posValid = false;
            s_txc.anchor = -1;   // (#3285) 清选区
            imeTextEditSet(false);   // (#2952 R5) 退出文本模式: IME 关闭
            g_viewer.needsUpdate = true;
        }
        return;
    }
    bool changed = false;
    // (#3285) 选区区间(锚点有效时): [lo,hi) 字节范围
    auto selRange = [&]() {
        if (s_txc.anchor < 0) return std::pair<int,int>(0, 0);
        return std::pair<int,int>(std::min(s_txc.anchor, s_txc.bytePos),
                                  std::max(s_txc.anchor, s_txc.bytePos));
    };
    // 字符队列: imgui 后端 WM_CHAR/IME 整理结果 — 插入光标位置(有选区=替换)。
    // (#3286) 代理对合并发生在 imgui AddInputCharacterUTF16(IMGUI_USE_WCHAR32,
    // InputQueueCharacters 恒为完整 UTF-32 码点), 此处无需再合并。
    for (int qi = 0; qi < io.InputQueueCharacters.Size; qi++) {
        unsigned cp = (unsigned)io.InputQueueCharacters[qi];
        if (cp < ' ') continue;     // 控制字符走导航键分支(Enter=换行)
        std::string ins;
        utf32ToUtf8(cp, ins);
        auto [lo, hi] = selRange();
        if (s_txc.anchor >= 0) {    // 有选区: 键入替换选区
            txt.erase((size_t)lo, (size_t)(hi - lo));
            s_txc.bytePos = lo; s_txc.anchor = -1;
        }
        txt.insert((size_t)s_txc.bytePos, ins);
        s_txc.bytePos += (int)ins.size();
        changed = true;
    }
    // 导航/编辑键: KeysDown polling(IsKeyPressed 内建重复逻辑)
    if (ImGui::IsKeyPressed(ImGuiKey_Backspace, true)) {
        auto [lo, hi] = selRange();
        if (s_txc.anchor >= 0) {          // 有选区: 整体删除
            txt.erase((size_t)lo, (size_t)(hi - lo));
            s_txc.bytePos = lo; s_txc.anchor = -1; changed = true;
        } else if (s_txc.bytePos > 0) {
            int p = utf8PrevChar(txt, s_txc.bytePos);
            txt.erase(p, (size_t)(s_txc.bytePos - p));
            s_txc.bytePos = p;
            changed = true;
        }
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Delete, true)) {
        auto [lo, hi] = selRange();
        if (s_txc.anchor >= 0) {          // 有选区: 整体删除
            txt.erase((size_t)lo, (size_t)(hi - lo));
            s_txc.bytePos = lo; s_txc.anchor = -1; changed = true;
        } else if (s_txc.bytePos < (int)txt.size()) {
            txt.erase((size_t)s_txc.bytePos,
                      (size_t)utf8CharLen((unsigned char)txt[s_txc.bytePos]));
            changed = true;
        }
    }
    // (#3285/#3286) 剪贴板: Ctrl+C/X/V/A。X 无选区 = no-op(标准编辑器语义,
    // 旧"复制全文不删除"既意外又可能覆盖剪贴板); C 无选区复制=全文(保留)
    if (io.KeyCtrl) {
        if (ImGui::IsKeyPressed(ImGuiKey_C, true)) {
            auto [lo, hi] = selRange();
            ImGui::SetClipboardText(s_txc.anchor >= 0
                ? txt.substr((size_t)lo, (size_t)(hi - lo)).c_str()
                : txt.c_str());
        } else if (ImGui::IsKeyPressed(ImGuiKey_X, true)) {
            auto [lo, hi] = selRange();
            if (s_txc.anchor >= 0) {
                ImGui::SetClipboardText(txt.substr((size_t)lo, (size_t)(hi - lo)).c_str());
                txt.erase((size_t)lo, (size_t)(hi - lo));
                s_txc.bytePos = lo; s_txc.anchor = -1; changed = true;
            }
        } else if (ImGui::IsKeyPressed(ImGuiKey_V, true)) {
            const char* clip = ImGui::GetClipboardText();
            if (clip && *clip) {
                std::string ins(clip);   // \r\n 归一为 \n(剪贴板跨平台口径)
                for (char& ch : ins) if (ch == '\r') ch = '\n';
                auto [lo, hi] = selRange();
                if (s_txc.anchor >= 0) {
                    txt.erase((size_t)lo, (size_t)(hi - lo));
                    s_txc.bytePos = lo; s_txc.anchor = -1;
                }
                txt.insert((size_t)s_txc.bytePos, ins);
                s_txc.bytePos += (int)ins.size();
                changed = true;
            }
        } else if (ImGui::IsKeyPressed(ImGuiKey_A, true)) {
            s_txc.anchor = 0; s_txc.bytePos = (int)txt.size();   // 全选
        }
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Enter, true) ||
        ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, true)) {
        txt.insert((size_t)s_txc.bytePos, "\n");
        s_txc.bytePos += 1;
        changed = true;
    }
    // (#3286修) Shift+导航键 = 扩展选区: 按住 Shift 移动前锚点未锁存则先锁存
    // 当前光标位(此后移动=选区生长); 无 Shift 的移动收起选区。旧实现只清不
    // 设 → Shift+方向键光标移动但选区永不建立 = 选文本/剪切全失效的根因。
    const bool shift = io.KeyShift;
    auto navAnchor = [&]() {
        if (shift) {
            if (s_txc.anchor < 0) s_txc.anchor = s_txc.bytePos;
        } else {
            s_txc.anchor = -1;
        }
    };
    if (ImGui::IsKeyPressed(ImGuiKey_Home, true)) {
        navAnchor();
        size_t nl = txt.rfind('\n', (size_t)std::max(0, s_txc.bytePos - 1));
        s_txc.bytePos = nl == std::string::npos ? 0 : (int)nl + 1;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_End, true)) {
        navAnchor();
        size_t nl = txt.find('\n', (size_t)s_txc.bytePos);
        s_txc.bytePos = nl == std::string::npos ? (int)txt.size() : (int)nl;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true) && s_txc.bytePos > 0) {
        navAnchor();
        s_txc.bytePos = utf8PrevChar(txt, s_txc.bytePos);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, true) &&
        s_txc.bytePos < (int)txt.size()) {
        navAnchor();
        s_txc.bytePos += utf8CharLen((unsigned char)txt[s_txc.bytePos]);
    }
    if (changed) {
        // (#16190) 光标在文本尾部输入/粘贴 → 本次排版不换行, 框自动加长
        if (s_txc.bytePos >= (int)txt.size()) fi->noWrapNext = true;
        resolveItemFontPath(*fi);   // (#2951) 编辑后字体路径补齐(烘焙/写回用)
        rebakeTextLayer(fl);        // GDI 排版+烘焙=真所见即所得
        ctx.markDirty();
        g_viewer.needsUpdate = true;
        txPushEditOp(ctx.textParams.focusLayer, ctx.textParams.focusItem, s_txOpBase, *fi);
        s_txOpOpen = true;
    }
}

// (#2951) 焦点文本框光标: 文本行内光标位置画闪烁竖线(0.5s 翻转, 整型坐标无
// 抖动)。行位置经独立排版(临时对象跑 layoutTextItem, 不落 it.lines — 烘焙
// 后 lines 已清空且写回不该带 LS); 行内前缀宽经 textItemMeasureWidth(同款
// GDI 字体链路)。唯一新增绘制, 无任何 imgui 窗口。
void editorTextDrawCaret(EditorContext& ctx, ImDrawList* dl) {
    fccedit::TextItem* fi = ctx.focusTextItem();
    if (!fi || !dl) return;
    Layer* fl = ctx.layers[ctx.textParams.focusLayer].get();
    if (!fl || fl->locked) return;
    if (ctx.pageMode() && fl->page != ctx.currentEditPage()) { s_txc.posValid = false; return; }
    // (#2951) 光标闪烁需持续出帧: 静态场景休眠门(main_dx11.cpp:6350)会跳帧,
    // 不唤醒则光标停在最后一次渲染帧的亮/灭态
    g_viewer.needsUpdate = true;
    const int bytePos = std::clamp(s_txc.bytePos, 0, (int)fi->text.size());
    // 独立排版(不污染 fi->lines)
    fccedit::TextItem tmp = *fi;
    fccedit::layoutTextItem(tmp, ctx.canvasW, ctx.canvasH);
    float x = fi->x * ctx.canvasW;          // 光标行首 x(空文本=框左)
    float baseline = fccedit::textItemBaselinePx(*fi, ctx.canvasH);   // 与排版同源口径
    if (!tmp.lines.empty()) {
        // 光标字节偏移 → (行, 行内字节): 按 it.text 字节起点定位(显式 \n 不漂移)
        int li = (int)tmp.lines.size() - 1, start = 0;
        size_t cursor = 0;
        for (int k = 0; k < (int)tmp.lines.size(); k++) {
            const std::string& lt = tmp.lines[k].text;
            int st;
            if (lt.empty()) { st = (int)cursor; cursor += 1; }        // 空行(显式换行)
            else { size_t p = txLineByteStart(fi->text, lt, cursor); st = (int)p; cursor = p + lt.size(); }
            if (bytePos <= st + (int)lt.size()) { li = k; start = st; break; }
            start = st;
        }
        const fccedit::TextLine& ln = tmp.lines[li];
        x = ln.x;
        baseline = ln.y;
        int inLine = std::clamp(bytePos - start, 0, (int)ln.text.size());
        if (inLine > 0)
            x += fccedit::textItemMeasureWidth(tmp, ln.text.substr(0, (size_t)inLine));
    }
    // 画布坐标 → 屏幕坐标(整型化)
    float sx, sy;
    ctx.canvasToScreen(x, baseline, sx, sy);
    // (#2952 R5) 缓存光标屏幕位(IME 候选窗跟随; 熄灭半周期也要有位置)
    s_txc.sx = (float)(int)sx;
    s_txc.sy = (float)(int)sy;
    s_txc.posValid = true;
    imeTextEditSet(true, s_txc.sx, s_txc.sy);   // 开 IME + 候选窗跟光标
    // (#3285) 选区高亮: 逐行按字节区间画半透明矩形(不随光标闪烁)
    if (s_txc.anchor >= 0 && !tmp.lines.empty()) {
        const int lo = std::min(s_txc.anchor, bytePos), hi = std::max(s_txc.anchor, bytePos);
        size_t cursor = 0;
        for (int k = 0; k < (int)tmp.lines.size(); k++) {
            const std::string& lt = tmp.lines[k].text;
            int st;
            if (lt.empty()) { st = (int)cursor; cursor += 1; }
            else { size_t p = txLineByteStart(fi->text, lt, cursor); st = (int)p; cursor = p + lt.size(); }
            const int end = st + (int)lt.size();
            if (hi <= st || lo >= end) continue;   // 行与选区无交叠
            const fccedit::TextLine& ln = tmp.lines[k];
            float xa = ln.x, xb = ln.x;
            if (lo > st) xa += fccedit::textItemMeasureWidth(tmp, lt.substr(0, (size_t)(lo - st)));
            if (hi < end) xb += fccedit::textItemMeasureWidth(tmp, lt.substr(0, (size_t)(hi - st)));
            float ra, rb, ya, yb;
            ctx.canvasToScreen(xa, ln.y, ra, ya);
            ctx.canvasToScreen(xb, ln.y, rb, yb);
            const float fs2 = std::max(1.f, fi->fontSizePx) * ctx.viewScale;
            dl->AddRectFilled({(float)(int)ra, (float)(int)(ya - fs2 * 0.85f)},
                              {(float)(int)rb, (float)(int)(ya + fs2 * 0.25f)},
                              IM_COL32(80, 140, 255, 90));
        }
    }
    // 闪烁: 0.5s 周期翻转(熄灭半周期不画)
    if ((uint64_t)(ImGui::GetTime() * 2.0) & 1) return;
    const float fs = std::max(1.f, fi->fontSizePx) * ctx.viewScale;
    const float cw = std::max(1.f, std::round(fs * 0.06f));   // 竖线宽
    const float top = (float)(int)(sy - fs * 0.85f);
    const float bot = (float)(int)(sy + fs * 0.25f);
    const float cx0 = (float)(int)sx;
    dl->AddCallback(invertBlendOnCb, nullptr);   // (#16187) 光标反色渲染
    dl->AddRectFilled({cx0, top}, {cx0 + cw, bot}, IM_COL32_WHITE);
    dl->AddCallback(invertBlendOffCb, nullptr);
}

// ── 工具参数持久化 (#14297/#14298风主令): 前景/背景色 + 画笔/橡皮擦/渐变填充
// 参数 → fcc.json "editor_tools" (全局, 非按图)。每帧快照比对覆盖全部写入口
// (色板/取色器/滑条/形状按钮/下拉), 变化后防抖0.6s落盘; exitEditor 经
// editorToolPrefsFlush 立即落盘; 首次进入编辑器读回并应用到上下文。
static EditorToolPrefs s_tpSnap;
static bool s_tpLoaded=false, s_tpDirty=false;
static double s_tpLastChange=0.0;

static EditorToolPrefs tpFromCtx(EditorContext& ctx){
    EditorToolPrefs p;
    memcpy(p.fg,ctx.brush.color,4);
    memcpy(p.bg,ctx.gradient.c2,4);
    p.brushSize=ctx.brush.size; p.brushHardness=ctx.brush.hardness;
    p.brushOpacity=ctx.brush.opacity; p.brushShape=(int)ctx.brush.shape;
    p.brushSmooth=ctx.brush.smooth; p.brushVector=ctx.brush.vectorMode;
    p.crossCursor=ctx.cursor.crossCursor; p.pixelZoom=ctx.cursor.pixelZoom;
    p.eraserSize=ctx.eraser.size; p.eraserHardness=ctx.eraser.hardness;
    p.eraserOpacity=ctx.eraser.opacity; p.eraserShape=(int)ctx.eraser.shape;
    p.gradientType=ctx.gradient.type;
    return p;
}
static bool tpSame(const EditorToolPrefs&a,const EditorToolPrefs&b){
    return memcmp(a.fg,b.fg,4)==0 && memcmp(a.bg,b.bg,4)==0
        && a.brushSize==b.brushSize && a.brushHardness==b.brushHardness
        && a.brushOpacity==b.brushOpacity && a.brushShape==b.brushShape
        && a.brushSmooth==b.brushSmooth && a.brushVector==b.brushVector
        && a.crossCursor==b.crossCursor && a.pixelZoom==b.pixelZoom
        && a.eraserSize==b.eraserSize && a.eraserHardness==b.eraserHardness
        && a.eraserOpacity==b.eraserOpacity && a.eraserShape==b.eraserShape
        && a.gradientType==b.gradientType;
}
static void editorToolPrefsTick(EditorContext& ctx){
    if(!s_tpLoaded){
        EditorToolPrefs p;
        if(editorLoadToolPrefs(p)){
            memcpy(ctx.brush.color,p.fg,4);
            memcpy(ctx.gradient.c2,p.bg,4);
            ctx.brush.size=p.brushSize; ctx.brush.hardness=p.brushHardness;
            ctx.brush.shape=(BrushShape)p.brushShape;
            ctx.brush.smooth=p.brushSmooth; ctx.brush.vectorMode=p.brushVector;
            ctx.cursor.crossCursor=p.crossCursor; ctx.cursor.pixelZoom=p.pixelZoom;
            ctx.eraser.size=p.eraserSize; ctx.eraser.hardness=p.eraserHardness;
            ctx.eraser.shape=(BrushShape)p.eraserShape;
            ctx.gradient.type=p.gradientType;
            // 透明度与前景色alpha同源(#14072-8): 以持久化透明度回写alpha
            ctx.brush.opacity=std::clamp(p.brushOpacity,0.f,1.f);
            ctx.brush.color[3]=(uint8_t)(ctx.brush.opacity*255.f+0.5f);
            ctx.eraser.opacity=std::clamp(p.eraserOpacity,0.f,1.f);
        }
        s_tpSnap=tpFromCtx(ctx); s_tpLoaded=true;
    }
    EditorToolPrefs cur=tpFromCtx(ctx);
    if(!tpSame(cur,s_tpSnap)){ s_tpSnap=cur; s_tpDirty=true; s_tpLastChange=ImGui::GetTime(); }
    if(s_tpDirty && ImGui::GetTime()-s_tpLastChange>0.6){
        editorSaveToolPrefs(s_tpSnap); s_tpDirty=false;
    }
}
void editorToolPrefsFlush(){
    if(s_tpDirty){ editorSaveToolPrefs(s_tpSnap); s_tpDirty=false; }
}
static bool toolBtn(Tool tool,EdIcon icon,const char* tip,float btnSz=30.f,bool disabled=false){
    auto&ctx=editorCtx();bool sel=ctx.currentTool==tool;
    ImGuiWindow*w=ImGui::GetCurrentWindow();if(w->SkipItems)return false;
    ImGui::PushID((int)tool);ImGuiID gid=w->GetID("#tb");
    ImRect bb(w->DC.CursorPos,{w->DC.CursorPos.x+btnSz,w->DC.CursorPos.y+btnSz});
    ImGui::ItemSize(ImVec2(btnSz,btnSz),0);if(!ImGui::ItemAdd(bb,gid)){ImGui::PopID();return false;}
    // 纯手动鼠标检测: 不使用ButtonBehavior(它会响应右键导致工具切换)
    bool hov=bb.Contains(ImGui::GetIO().MousePos)&&!disabled;
    bool lclk=hov&&ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    bool rclk=hov&&ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    ImDrawList*dl=w->DrawList;
    if(disabled){
        dl->AddRectFilled(bb.Min,bb.Max,IM_COL32(40,40,45,150),4.f);
        drawIcon(dl,icon,bb.GetCenter(),btnSz*0.5f,eIcDim(180));
    } else if(sel)dl->AddRectFilled(bb.Min,bb.Max,eSel(220),4.f);
    else if(hov)dl->AddRectFilled(bb.Min,bb.Max,eHov(200),4.f);
    if(!disabled)drawIcon(dl,icon,bb.GetCenter(),btnSz*0.5f,sel?eIcHi(255):eIc(255));
    if(hov)uiTip("%s",tip);
    // 右键: 设置右键功能 (不切换工具)
    if(rclk){s_rightClickTool=tool;}
    // 左键: 切换工具
    if(lclk&&ctx.currentTool!=tool){ctx.currentTool=tool;editorResetInteractionState();}
    ImGui::PopID();return lclk;
}

// 通用图标按钮 (用于图层面板等) — 返回true=左键点击
static bool iconBtn(EdIcon icon,const char* tip,float size=24.f,bool active=false,ImU32 customCol=0,bool dimIdle=false){
    ImGuiWindow*w=ImGui::GetCurrentWindow();if(w->SkipItems)return false;
    ImGuiID gid=w->GetID(tip);
    ImRect bb(w->DC.CursorPos,{w->DC.CursorPos.x+size,w->DC.CursorPos.y+size});
    ImGui::ItemSize(ImVec2(size,size),0);if(!ImGui::ItemAdd(bb,gid))return false;
    // 纯手动鼠标检测: 左键=点击, 右键=不触发(由各调用方自行处理右键)
    bool hov=bb.Contains(ImGui::GetIO().MousePos);
    bool lclk=hov&&ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    bool rclk=hov&&ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    ImDrawList*dl=w->DrawList;
    if(active)dl->AddRectFilled(bb.Min,bb.Max,eSel(200),3.f);
    else if(hov)dl->AddRectFilled(bb.Min,bb.Max,eHov(180),3.f);
    // (#15159-4风主令) 开关型按钮(dimIdle): 激活=图标常规亮度(不用高亮白);
    // 非激活=常规亮度×70%(变暗30%), 激活/非激活以图标亮度+底色双重区分
    ImU32 col=customCol?customCol:(active?(dimIdle?eIc(255):eIcHi(255)):eIc(255));
    if(!active&&!customCol&&dimIdle){
        ImU32 r=(col&0xFF),g=((col>>8)&0xFF),b=((col>>16)&0xFF);
        col=IM_COL32(r*7/10,g*7/10,b*7/10,255);
    }
    drawIcon(dl,icon,bb.GetCenter(),size*0.72f,col);
    if(hov)uiTip("%s",tip);
    // 右键不触发点击
    return lclk&&!rclk;
}

// ============================================================================
// 内联面板: 调光调色/滤镜/画布/AI (嵌入工具面板，非独立窗口)
// ============================================================================

// GPU调光调色 每图层状态 (需求#2734-6: 调色参数为图层数据, 多图层各自实时渲染)
struct AdjLayerState {
    render::TexHandle baseTex = render::INVALID_TEX; // 基线纹理(调色前原始像素)
    std::vector<uint8_t> baseSnapshot;               // 原始像素CPU快照
    int w = 0, h = 0;
    EditorAdjustData prev;
    bool prevInit = false;
    uint64_t prevRangeSig = 0;  // (#2749) 范围签名(链接层身份+蒙版内容代数)
    bool gpuDirty = false;   // GPU调色纹理已改, pixels需回读同步
};
static std::unordered_map<const Layer*, AdjLayerState> s_adjStates;
// 共用临时纹理(调色管线中间缓冲, 各层复用, 尺寸不符时重建)
static render::TexHandle s_adjTempTexA = render::INVALID_TEX;
static render::TexHandle s_adjTempTexB = render::INVALID_TEX;
static int s_adjTempW = 0, s_adjTempH = 0;

// 调色基线失效: 图层像素被整图修改(旋转/翻转/烘焙/编辑)后调用; nullptr=全部
// 销毁基线纹理+状态 → 下帧editorPreRenderAdjust按需重建,
// 否则旧基线经GPU调色管线覆盖纹理, editorSyncGpuPixels回读会把旧内容写回pixels。
static void invalidateAdjustBaseline(const Layer* only = nullptr){
    if(only){
        auto it=s_adjStates.find(only);
        if(it==s_adjStates.end())return;
        if(render::g_backend&&it->second.baseTex!=render::INVALID_TEX)
            render::g_backend->destroyTexture(it->second.baseTex);
        s_adjStates.erase(it);
        return;
    }
    if(render::g_backend)
        for(auto&kv:s_adjStates)
            if(kv.second.baseTex!=render::INVALID_TEX)
                render::g_backend->destroyTexture(kv.second.baseTex);
    s_adjStates.clear();
}

// 编辑前烘焙 (需求#2734-6): 图层有实时调色参数时, 把当前GPU调色结果固化到
// pixels并清除参数 — 编辑(画笔/填充/渐变/文字等)所见即所得, 且笔迹回读不会
// 把调色像素污染进原始基线。调用方随后的操作负责pushHistorySnapshot。
void bakeAdjustForEdit(Layer* l){
    if(!l||l->adjust.isDefault())return;
    if(render::g_backend){
        render::TexHandle tex=(render::TexHandle)l->texHandle;
        if(tex!=render::INVALID_TEX&&!l->texDirty){
            std::vector<uint8_t> buf((size_t)l->w*l->h*4);
            render::g_backend->readbackTexture(tex,buf.data(),0,0,l->w,l->h);
            l->pixels=std::move(buf);
        }
    }
    l->adjust.reset();
    invalidateAdjustBaseline(l);
}

// (#2735任务4) GPU路径烘焙: 清调色参数+失效基线, GPU纹理内容即烘焙结果,
// pixels延迟到变形会话结束异步回读时同步 — 纯GPU零回读。
static void bakeAdjustForEditGPU(Layer* l){
    if(!l||l->adjust.isDefault())return;
    l->adjust.reset();
    invalidateAdjustBaseline(l);
    l->texDirty = false; // GPU纹理=权威内容(会话已copyTexture快照)
}

// (#2735任务4) 图层本地↔画布仿射展开(canvasToLayerLocal/layerLocalToCanvas
// 同源数学, 2x3行主序), GPU warp shader内做坐标变换。
static void layerWarpAffine(const Layer* l, float outL2C[6], float outC2L[6]){
    float lcx=l->w*0.5f, lcy=l->h*0.5f;
    float sx=l->scaleX, sy=l->scaleY;
    if(std::abs(sx)<0.001f) sx=sx<0.f?-0.001f:0.001f;
    if(std::abs(sy)<0.001f) sy=sy<0.f?-0.001f:0.001f;
    float rot=l->rotation*3.14159265358979f/180.f;
    float c=std::cos(rot), s=std::sin(rot);
    outL2C[0]=sx*c;      outL2C[1]=-sy*s; outL2C[2]=l->effOffX()+lcx-lcx*outL2C[0]-lcy*outL2C[1];   // (#3046) 有效偏移
    outL2C[3]=sx*s;      outL2C[4]=sy*c;  outL2C[5]=l->effOffY()+lcy-lcx*outL2C[3]-lcy*outL2C[4];
    outC2L[0]=c/sx;      outC2L[1]=s/sx;  outC2L[2]=lcx-(l->effOffX()+lcx)*outC2L[0]-(l->effOffY()+lcy)*outC2L[1];
    outC2L[3]=-s/sy;     outC2L[4]=c/sy;  outC2L[5]=lcy-(l->effOffX()+lcx)*outC2L[3]-(l->effOffY()+lcy)*outC2L[4];
}


// ── 烘焙辅助 (需求#2734-6: 多图层) ──
// 确保共用临时纹理尺寸匹配(不符时重建)
// tempC(#2749): 调色范围合成的目的地(基线⊕管线结果按线框/蒙版并集 lerp),
// 与 base/filtered 分离避免读写同纹理(DX11 hazard)。
static render::TexHandle s_adjTempTexC = render::INVALID_TEX;
static bool ensureAdjTemps(int w, int h) {
    if (!render::g_backend) return false;
    if (s_adjTempTexA != render::INVALID_TEX && s_adjTempTexB != render::INVALID_TEX &&
        s_adjTempTexC != render::INVALID_TEX &&
        s_adjTempW == w && s_adjTempH == h) return true;
    if (s_adjTempTexA != render::INVALID_TEX) render::g_backend->destroyTexture(s_adjTempTexA);
    if (s_adjTempTexB != render::INVALID_TEX) render::g_backend->destroyTexture(s_adjTempTexB);
    if (s_adjTempTexC != render::INVALID_TEX) render::g_backend->destroyTexture(s_adjTempTexC);
    s_adjTempTexA = render::g_backend->createStagingTexture(w, h);
    s_adjTempTexB = render::g_backend->createStagingTexture(w, h);
    s_adjTempTexC = render::g_backend->createStagingTexture(w, h);
    s_adjTempW = w; s_adjTempH = h;
    return s_adjTempTexA != render::INVALID_TEX && s_adjTempTexB != render::INVALID_TEX &&
           s_adjTempTexC != render::INVALID_TEX;
}
// 烘焙源: 图层基线有效且pixels未被直接修改(texDirty) → 基线纹理;
// 否则用pixels上传tempA (与预览管线一致, 只烘焙对应组、不重复其他组效果)
static render::TexHandle bakeSrcTex(Layer* l) {
    auto it = s_adjStates.find(l);
    render::TexHandle src = (it != s_adjStates.end()) ? it->second.baseTex : render::INVALID_TEX;
    if (l->texDirty || src == render::INVALID_TEX) {
        render::g_backend->updateTextureSubData(s_adjTempTexA, l->pixels.data(), 0, 0, l->w, l->h);
        return s_adjTempTexA;
    }
    return src;
}


// (#2749) 选中含线框/蒙版图层时把它们记为未应用调色参数的范围链接(并集);
// 无此类选中 → 清空(不限制范围)。实现见 EditorContext::syncAdjustMaskLinks。
static void syncAdjustLinksFromSelection(EditorContext& ctx, const std::vector<Layer*>& targets){
    ctx.syncAdjustMaskLinks(targets);
}

// (#2749) 调色范围合成辅助: adjust.maskLinks 非空时, 管线结果(filtered)只作用于
// 链接的线框/蒙版图层的并集内(画布空间蒙版), 范围外保持基线(baseTex)。
// 返回: 0=无范围限制(filtered 即最终结果), 1=已合成到 dst, -1=GPU未就绪(下帧重试)
static int blendAdjustInRange(EditorContext& ctx, Layer* l, render::TexHandle dst,
                              render::TexHandle baseTex, render::TexHandle filteredTex) {
    if (!l->adjust.hasLinks()) return 0;
    render::TexHandle maskRT = buildAdjustMaskRT(ctx, l->adjust);
    if (maskRT == render::INVALID_TEX) return 0;   // 链接图层已不存在: 不限范围
    render::Mat4 mvp;
    buildLayerCanvasClipMVP(mvp, l, ctx.canvasW, ctx.canvasH);
    bool ok = render::g_backend->adjustMaskBlendPass(dst, baseTex, filteredTex, maskRT, &mvp);
    render::g_backend->destroyTexture(maskRT);
    return ok ? 1 : -1;
}
// 滤镜"应用"按钮 (需求#2734-6): 选中未锁定像素图层的滤镜效果经GPU烘焙到各自像素,
// 滤镜参数恢复默认。调光调色/美颜保持非破坏性(参数不动); 烘焙pass调光调色置零。
void editorBakeFilters(){
    auto&ctx=editorCtx();
    auto targets=ctx.collectPaintTargets();
    if(targets.empty()){ g_viewer.showToast(_("请先选中像素图层")); return; }
    syncAdjustLinksFromSelection(ctx,targets);   // (#2749) 选中线框/蒙版=限定烘焙范围
    bool any=false;
    for(Layer*bg:targets){
        if(!render::g_backend||bg->w<=0||bg->h<=0) continue;
        auto&a=bg->adjust;
        int w=bg->w,h=bg->h;
        bool hasBlur=a.blur_radius>0.5f;
        bool hasFx=hasBlur||a.sharpen_amount>0.001f||a.noise_amount>0.001f||
            a.vignette_amount>0.001f||a.film_amount>0.001f||a.vintage_amount>0.001f;
        if(!hasFx) continue;   // 该层无滤镜变更: 跳过
        if(!ensureAdjTemps(w,h)){ g_viewer.showToast(_("滤镜应用失败: GPU资源不足")); return; }
        render::TexHandle baseTex=bakeSrcTex(bg);
        render::TexHandle src=baseTex;
        if(hasBlur){
            render::g_backend->applyBlurPass(src,s_adjTempTexB,w,h,a.blur_radius,0);
            render::g_backend->applyBlurPass(s_adjTempTexB,s_adjTempTexA,w,h,a.blur_radius,1);
            src=s_adjTempTexA;
        }
        render::Backend::AdjustParams ap={};
        ap.sharpenAmount=a.sharpen_amount;
        ap.noiseAmount=a.noise_amount;
        ap.vignetteAmount=a.vignette_amount; ap.vignetteSize=a.vignette_size;
        ap.filmAmount=a.film_amount; ap.vintageAmount=a.vintage_amount;
        ap.scratchSeed=a.scratch_seed;
        ap.imgW=(float)w; ap.imgH=(float)h;
        render::g_backend->applyAdjustments(src,s_adjTempTexB,w,h,ap);
        // (#2749) 有范围链接: 效果只烘进线框/蒙版并集内, 范围外保持原像素
        int bl=blendAdjustInRange(ctx,bg,s_adjTempTexC,baseTex,s_adjTempTexB);
        if(bl<0){ g_viewer.showToast(_("滤镜应用失败: 范围合成着色器未就绪，请重试")); return; }
        render::g_backend->readbackTexture(bl==1?s_adjTempTexC:s_adjTempTexB,bg->pixels.data(),0,0,w,h);
        a.blur_radius=0; a.sharpen_amount=0; a.noise_amount=0;
        a.vignette_amount=0; a.vignette_size=1;
        a.film_amount=0; a.vintage_amount=0;
        if(a.isDefault())a.maskLinks.clear();   // 参数全烘焙: 范围链接不再需要
        a.hasData=!a.isDefault();
        invalidateAdjustBaseline(bg);
        bg->texDirty=true; bg->markFullChange(); bg->invalidateDirtyRect();
        any=true;
    }
    if(!any) return;
    ctx.adjustData=targets[0]->adjust;   // UI镜像刷新(该类参数已清, 另两类保留)
    ctx.markDirty();
    pushHistorySnapshot();
    g_viewer.needsUpdate=true;
    g_viewer.showToast(_("滤镜已应用"));
}

// 调光调色"应用"按钮 (需求#2734-6): 选中未锁定像素图层的调光调色效果烘焙到各自像素。
void editorBakeTone(){
    auto&ctx=editorCtx();
    auto targets=ctx.collectPaintTargets();
    if(targets.empty()){ g_viewer.showToast(_("请先选中像素图层")); return; }
    syncAdjustLinksFromSelection(ctx,targets);   // (#2749) 选中线框/蒙版=限定烘焙范围
    bool any=false;
    for(Layer*bg:targets){
        if(!render::g_backend||bg->w<=0||bg->h<=0) continue;
        auto&a=bg->adjust;
        int w=bg->w,h=bg->h;
        bool hasTone=a.hdr_exposure!=0||a.hdr_highlight!=0||a.hdr_shadow!=0||
            a.bc_brightness!=0||a.bc_contrast!=0||
            a.hsl_hue!=0||a.hsl_saturation!=0||a.hsl_lightness!=0||
            a.levels_black!=0||a.levels_white!=255||a.levels_gamma!=1.0f||
            a.cb_temp!=0||a.cb_tint!=0;
        if(!hasTone) continue;
        if(!ensureAdjTemps(w,h)){ g_viewer.showToast(_("调光调色应用失败: GPU资源不足")); return; }
        render::TexHandle baseTex=bakeSrcTex(bg);
        render::Backend::AdjustParams ap={};
        ap.hdrExposure=a.hdr_exposure; ap.hdrHighlight=a.hdr_highlight; ap.hdrShadow=a.hdr_shadow;
        ap.bcBrightness=a.bc_brightness; ap.bcContrast=a.bc_contrast;
        ap.hslHue=a.hsl_hue; ap.hslSaturation=a.hsl_saturation; ap.hslLightness=a.hsl_lightness;
        ap.levelsBlack=a.levels_black; ap.levelsWhite=a.levels_white; ap.levelsGamma=a.levels_gamma;
        ap.cbTemp=a.cb_temp; ap.cbTint=a.cb_tint;
        render::g_backend->applyAdjustments(baseTex,s_adjTempTexB,w,h,ap);
        // (#2749) 有范围链接: 效果只烘进线框/蒙版并集内, 范围外保持原像素
        int bl=blendAdjustInRange(ctx,bg,s_adjTempTexC,baseTex,s_adjTempTexB);
        if(bl<0){ g_viewer.showToast(_("调光调色应用失败: 范围合成着色器未就绪，请重试")); return; }
        render::g_backend->readbackTexture(bl==1?s_adjTempTexC:s_adjTempTexB,bg->pixels.data(),0,0,w,h);
        a.hdr_exposure=0; a.hdr_highlight=0; a.hdr_shadow=0;
        a.bc_brightness=0; a.bc_contrast=0;
        a.hsl_hue=0; a.hsl_saturation=0; a.hsl_lightness=0;
        a.levels_black=0; a.levels_white=255; a.levels_gamma=1.0f;
        a.cb_temp=0; a.cb_tint=0;
        if(a.isDefault())a.maskLinks.clear();   // 参数全烘焙: 范围链接不再需要
        a.hasData=!a.isDefault();
        invalidateAdjustBaseline(bg);
        bg->texDirty=true; bg->markFullChange(); bg->invalidateDirtyRect();
        any=true;
    }
    if(!any) return;
    ctx.adjustData=targets[0]->adjust;   // UI镜像刷新(该类参数已清, 另两类保留)
    ctx.markDirty();
    pushHistorySnapshot();
    g_viewer.needsUpdate=true;
    g_viewer.showToast(_("调光调色已应用"));
}

// 美颜"应用"按钮 (需求#2734-6): 选中未锁定像素图层的美颜效果烘焙到各自像素。
void editorBakeBeauty(){
    auto&ctx=editorCtx();
    auto targets=ctx.collectPaintTargets();
    if(targets.empty()){ g_viewer.showToast(_("请先选中像素图层")); return; }
    syncAdjustLinksFromSelection(ctx,targets);   // (#2749) 选中线框/蒙版=限定烘焙范围
    bool any=false;
    for(Layer*bg:targets){
        if(!render::g_backend||bg->w<=0||bg->h<=0) continue;
        auto&a=bg->adjust;
        int w=bg->w,h=bg->h;
        bool hasFx=a.beauty_smooth>0.001f||a.beauty_whiten>0.001f||
            a.beauty_redden>0.001f||a.beauty_sharpen>0.001f||a.beauty_eye_brighten>0.001f;
        if(!hasFx) continue;
        if(!ensureAdjTemps(w,h)){ g_viewer.showToast(_("美颜应用失败: GPU资源不足")); return; }
        render::TexHandle baseTex=bakeSrcTex(bg);
        render::TexHandle src=baseTex;
        if(a.beauty_smooth>0.001f){
            render::g_backend->applyBeautySmooth(src,s_adjTempTexB,w,h,a.beauty_smooth);
            src=s_adjTempTexB;
        }
        render::Backend::BeautyParams bp={};
        bp.smooth=a.beauty_smooth;
        bp.whiten=a.beauty_whiten;
        bp.redden=a.beauty_redden;
        bp.sharpen=a.beauty_sharpen;
        bp.eyeBrighten=a.beauty_eye_brighten;
        bp.imgW=(float)w; bp.imgH=(float)h;
        render::TexHandle dst=(src==s_adjTempTexB)?s_adjTempTexA:s_adjTempTexB;
        render::g_backend->applyBeautyAdjust(src,dst,w,h,bp);

        // (#2749) 有范围链接: 效果只烘进线框/蒙版并集内, 范围外保持原像素
        int bl=blendAdjustInRange(ctx,bg,s_adjTempTexC,baseTex,dst);
        if(bl<0){ g_viewer.showToast(_("美颜应用失败: 范围合成着色器未就绪，请重试")); return; }
        render::g_backend->readbackTexture(bl==1?s_adjTempTexC:dst,bg->pixels.data(),0,0,w,h);
        a.beauty_smooth=0; a.beauty_whiten=0; a.beauty_redden=0;
        a.beauty_sharpen=0; a.beauty_eye_brighten=0;
        if(a.isDefault())a.maskLinks.clear();   // 参数全烘焙: 范围链接不再需要
        a.hasData=!a.isDefault();
        invalidateAdjustBaseline(bg);
        bg->texDirty=true; bg->markFullChange(); bg->invalidateDirtyRect();
        any=true;
    }
    if(!any) return;
    ctx.adjustData=targets[0]->adjust;   // UI镜像刷新(该类参数已清, 另两类保留)
    ctx.markDirty();
    pushHistorySnapshot();
    g_viewer.needsUpdate=true;
    g_viewer.showToast(_("美颜已应用"));
}


// ============================================================================
// 元数据条目编辑辅助 (导入/导出/独立编辑窗口状态)
// ============================================================================
// 元数据列表UI状态(文件级/帧级各一份): 分类折叠态 + (#15387/#15445)文本编辑面板
struct MetaListUiState {
    Layer* ownerLayer = nullptr;            // 帧级面板: 当前编辑图层(切换时重置窗口)
    // 「文本」/「文本文件」/「文件」三个可折叠分类的展开态(添加时自动展开相应类别)
    // (#15524/#15525风主令) 「文本文件」是一种**文件**(名称带 json/lua/txt 等文本扩展名),
    // .fcc 容器内部条目 .fcc.json/.fcc.history.json 属此类(名称只读), 不再混入「文本」。
    bool textOpen = true;
    bool textFileOpen = true;
    bool fileOpen = true;
    int nextAutoName = 1;                   // 自动名计数(文本N)
    // (#15445 风主令) 弹出文本编辑面板: 打开的条目下标(-1=无) + 编辑缓冲 + 面板状态
    int textEditIdx = -1;
    std::vector<char> winBuf;
    codeedit::PanelState textPanel;
    // (#15478风主令) 显式保存语义: winNeedFill=开窗需装载缓冲, winSynced=上次与条目
    // 同步的内容(条目被 lua meta.set/撤销等外部改动时重载缓冲, 编辑中不覆盖)
    bool winNeedFill = false;
    std::string winSynced;
    // (#15445/#15457) 内部条目编辑面板(可编辑, 改动写回容器): 打开的条目名(空=无)
    // + 缓冲 + 面板状态; intDirty=改动尚未成功写回(此时禁止按 mtime 重读覆盖)
    std::string intWinName;
    std::vector<char> intWinBuf;
    codeedit::PanelState intPanel;
    bool intDirty = false;
    // (#15457) rpc 强制展开/收起「元数据」折叠头(-1=不改, 自动化截图验收用)
    int headerForce = -1;
};
static MetaListUiState s_fileMetaUi;    // 文件级"元数据"类别(renderInlinePanels)
static MetaListUiState s_frameMetaUi;   // 帧级"元数据项目"(动画设置类别内)

// (#15524/#15525风主令) 条目是否属「文本文件」类: 名称带文本类扩展名(json/lua/txt/…)。
// 与存储 type 无关 — 导入的 .json/.lua type=binary, 但内容是文本; .fcc 内部条目
// (.fcc.json/.fcc.history.json)同样是文本文件。判定只看名称扩展名, 旧档一致适用。
// 返回分类: 0=文本(纯文本条目) 1=文本文件 2=文件(音频/其它二进制)
int editorMetaCategoryOf(const std::string& name, const std::string& type) {
    static const char* const kTextExts[] = {
        "json", "lua", "txt", "md", "markdown", "xml", "yaml", "yml", "ini",
        "cfg", "conf", "csv", "tsv", "log", "js", "ts", "py", "sh", "bat",
        "ps1", "c", "h", "cpp", "hpp", "toml", "css", "html", "htm"
    };
    const size_t dot = name.find_last_of('.');
    if (dot != std::string::npos && dot + 1 < name.size()) {
        std::string e = name.substr(dot + 1);
        for (auto& c : e) c = (char)tolower((unsigned char)c);
        for (const char* t : kTextExts) if (e == t) return 1;
    }
    return type == "text" ? 0 : 2;
}

// (#15387) 打开元数据文本/文本文件条目编辑面板(按条目名, 文件级列表)。
// UI 按钮与 rpc meta.edit 共用入口; 返回 false=无同名文本/文本文件条目。
bool editorOpenMetaTextEditor(const std::string& name) {
    auto& ctx = editorCtx();
    for (size_t i = 0; i < ctx.metadataItems.size(); i++) {
        const auto& it = ctx.metadataItems[i];
        if (it.name == name && editorMetaCategoryOf(it.name, it.type) != 2) {
            s_fileMetaUi.textEditIdx = (int)i;
            s_fileMetaUi.winNeedFill = true;   // 开窗装载缓冲(显式保存语义)
            s_fileMetaUi.textOpen = true;
            s_fileMetaUi.textFileOpen = true;  // 条目所在类别可见(截图验收)
            return true;
        }
    }
    return false;
}

// (#15445) 文本编辑面板本帧持焦判定 — 全局 Ctrl+F("打开文件位置")让路。
bool editorMetaPanelFocused() { return codeedit::panelFocused(); }

// (#15445) 文件级元数据文本编辑面板状态快照(rpc meta.panel)。
// textFileCatOpen=「文本文件」类别展开态(#15524风主令: 内部条目/ json/lua 条目属该类)。
void editorMetaPanelState(bool& open, bool& focused, bool& findOpen,
                          int& matches, int& langSel, int& editIdx, bool& textFileCatOpen) {
    open = s_fileMetaUi.textEditIdx >= 0;
    focused = s_fileMetaUi.textPanel.focused;
    findOpen = s_fileMetaUi.textPanel.findOpen;
    matches = s_fileMetaUi.textPanel.matches;
    langSel = s_fileMetaUi.textPanel.langSel;
    editIdx = s_fileMetaUi.textEditIdx;
    textFileCatOpen = s_fileMetaUi.textFileOpen;
}

// (#15445) 写入文件级编辑面板状态(rpc 驱动验收: 无键鼠也可展开查找/替换区与文本类别)。
void editorMetaPanelSet(bool findOpen, bool replaceOpen, const std::string& find, int lang,
                        int textOpen, int metaHeader, int textFileOpen) {
    auto& st = s_fileMetaUi;
    auto& ps = st.textPanel;
    ps.findOpen = findOpen;
    ps.replaceOpen = replaceOpen;
    size_t n = find.size() < 255 ? find.size() : 255;
    memcpy(ps.find, find.c_str(), n); ps.find[n] = 0;
    if (lang >= 0 && lang <= (int)codeedit::Lang::Xml) ps.langSel = lang;
    ps.matches = -1;                 // 重算命中(面板下一帧 ensureMatches)
    if (textOpen >= 0) st.textOpen = textOpen != 0;
    if (textFileOpen >= 0) st.textFileOpen = textFileOpen != 0;
    if (metaHeader >= 0) st.headerForce = metaHeader != 0 ? 1 : 0;
}

// (#15457) rpc 模拟编辑请求(meta.panel simIntEdit): 下一帧内部条目面板渲染后应用,
// 与真实编辑走同一条写回路径(无键鼠自动化验收用)。
static bool s_intSimPending = false;
static std::string s_intSimText;
bool editorMetaSimulateIntEdit(const std::string& text) {
    if (s_fileMetaUi.intWinName.empty()) return false;
    s_intSimText = text;
    s_intSimPending = true;
    return true;
}

// 前向声明: .fcc 内部条目全文读取(定义在元数据列表渲染区)
static std::string intEntryText(const std::string& path, const char* entryName);
// 前向声明: 「文件→导入」把外部文件内容载入编辑缓冲(#15478)
static void importTextFileIntoBuf(std::vector<char>& buf, codeedit::PanelState& st);

// (#15477风主令) 编辑缓冲 = 内容 + '\0' + 键入预留。InputText 激活期按 buf_size
// 截断: 容量恰等于内容长度时键入字符一律丢失(面板另有 CallbackResize 兜底)。
template <typename T>
static void fillEditBuf(std::vector<char>& b, const T* text, size_t len) {
    b.assign(text, text + len);
    b.push_back(0);
    constexpr size_t kSlack = 4096;
    if (b.size() < len + 1 + kSlack) b.resize(len + 1 + kSlack, 0);
}

// (#15457) 打开 .fcc 内部条目编辑面板(可编辑并写回容器) — rpc meta.panel
// openInternal 用: 无键鼠也能确定性验证「编辑」弹窗与写回链路。
bool editorMetaInternalOpen(const std::string& entryName) {
    auto& ctx = editorCtx();
    if (!fcp::isFccPath(ctx.sourceImagePath)) return false;
    if (entryName != fcp::kFcpMetaEntry && entryName != fcp::kFcpHistoryEntry) return false;
    auto& st = s_fileMetaUi;
    const std::string full = intEntryText(ctx.sourceImagePath, entryName.c_str());
    fillEditBuf(st.intWinBuf, full.data(), full.size());
    st.intWinName = entryName;
    st.intPanel.boundName.clear();   // 强制按新条目复位面板状态(记录 orig=全文)
    st.intDirty = false;
    st.textFileOpen = true;          // 展开「文本文件」类别(内部条目行在其中, 便于截图验收)
    return true;
}

// (#15457) 内部条目编辑面板状态快照(rpc meta.panel 验收)。
// textCategoryOpen=内部条目所在「文本文件」类别展开态(#15524风主令: 内部条目是文本文件)。
void editorMetaInternalState(bool& textCategoryOpen, bool& panelOpen, std::string& entry,
                             int& size, bool& dirty) {
    auto& st = s_fileMetaUi;
    textCategoryOpen = st.textFileOpen;
    panelOpen = !st.intWinName.empty();
    entry = st.intWinName;
    size = st.intWinBuf.empty() ? 0 : (int)st.intWinBuf.size() - 1;
    dirty = st.intDirty;
}
// 前向声明: 元数据列表通用渲染+单条目渲染(定义在renderInlinePanels之后, 两面板共用)
static void renderMetadataItemsList(EditorContext& ctx, std::vector<fcp::FcpMetadataItem>& items,
                                    MetaListUiState& ui, Layer* ownerLayer);
static bool renderMetaItem(EditorContext& ctx, std::vector<fcp::FcpMetadataItem>& items,
                           MetaListUiState& ui, size_t mi);

// 浏览文件并导入为元数据条目; 自动识别音频格式(扩展名)标记为audio,否则binary
// nameHint: 新条目名称提示(空则用文件名)
// targetLayer: 帧级导入目标图层(nullptr=文件级ctx.metadataItems)
// 元数据导入任务(工作线程生产, 主线程renderEditorPanels消费)
struct MetaImportJob { std::string type, name, ext; std::vector<uint8_t> bytes; Layer* target = nullptr; };
static std::mutex s_metaImportMtx;
static std::vector<MetaImportJob> s_metaImportQueue;

// 按扩展名识别音频格式(对话框过滤表同源)
static bool metaExtIsAudio(const std::string& ext) {
    static const char* kAudioExts[] = {
        "mp3", "flac", "wav", "ogg", "oga", "m4a", "aac", "opus", "wma", "ape",
        "mka", "aiff", "aif", "amr", "mid", "midi", "ac3", "dts", "alac", "caf", "cue"
    };
    std::string e = ext;
    for (auto& c : e) c = (char)tolower((unsigned char)c);
    if (!e.empty() && e[0] == '.') e = e.substr(1);
    for (const char* a : kAudioExts) if (e == a) return true;
    return false;
}

static void browseAndImportMetadataFile(EditorContext& ctx, const char* nameHint,
                                         Layer* targetLayer = nullptr) {
    (void)ctx;   // 状态更新延后到主线程drain
#ifdef _WIN32
    // COM对话框需STA线程: 用独立线程
    // 无类型参数 — 全部文件可选, 导入后按扩展名自动识别音频
    // 初始目录=当前查看/编辑图片目录(主线程快照)
    std::string initDir = fileDialogInitialDir();
    fcc::threads::spawn("editor/meta-import", [nameStr = std::string(nameHint ? nameHint : ""), targetLayer, initDir]() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        wchar_t szFile[MAX_PATH] = L"";
        std::wstring initDirW;
        if (!initDir.empty()) {
            int wl = MultiByteToWideChar(CP_UTF8, 0, initDir.c_str(), -1, nullptr, 0);
            if (wl > 1) { initDirW.resize(wl - 1);
                MultiByteToWideChar(CP_UTF8, 0, initDir.c_str(), -1, initDirW.data(), wl); }
        }
        OPENFILENAMEW ofn = {};
        ofn.lStructSize = sizeof(ofn);
        ofn.lpstrFile = szFile;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrInitialDir = initDirW.empty() ? nullptr : initDirW.c_str();
        ofn.lpstrFilter = L"所有文件\0*.*\0";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
        if (GetOpenFileNameW(&ofn)) {
            // UTF-16 → UTF-8
            int len = WideCharToMultiByte(CP_UTF8, 0, szFile, -1, nullptr, 0, nullptr, nullptr);
            std::string utf8Path(len > 0 ? len - 1 : 0, '\0');
            if (len > 1) WideCharToMultiByte(CP_UTF8, 0, szFile, -1, utf8Path.data(), len, nullptr, nullptr);
            CoUninitialize();
            // 读文件字节(不限长度)
            std::ifstream f(fs::u8path(utf8Path), std::ios::binary);
            if (!f) return;
            f.seekg(0, std::ios::end);
            size_t sz = (size_t)f.tellg();
            f.seekg(0);
            std::vector<uint8_t> bytes(sz);
            f.read((char*)bytes.data(), sz);
            bool ok = (f.good() || f.eof()) && !bytes.empty();
            f.close();
            if (!ok) return;
            // 名称: 提示名 > 完整文件名(含扩展名); 扩展名单独携带(音频识别)
            MetaImportJob job;
            std::string fn = utf8Path;
            auto slash = fn.find_last_of("\\/");
            if (slash != std::string::npos) fn = fn.substr(slash + 1);
            auto dot = fn.find_last_of('.');
            if (dot != std::string::npos) {
                job.ext = fn.substr(dot + 1);
                // 名称保留扩展名
            }
            job.name = nameStr.empty() ? fn : nameStr;
            job.bytes = std::move(bytes);
            job.target = targetLayer;
            // 队列交付主线程(EditorContext可能正被渲染遍历, 跨线程写不安全)
            {
                std::lock_guard<std::mutex> lk(s_metaImportMtx);
                s_metaImportQueue.push_back(std::move(job));
            }
        } else {
            CoUninitialize();
        }
    });   // #3115: 命名注册（STA对话框线程；模态未结束则退出屏障超时detach）
#endif
}

// 主线程消费元数据导入队列(renderEditorPanels每帧调用)
static void drainMetadataImportQueue() {
    if (s_metaImportQueue.empty()) return;
    std::vector<MetaImportJob> jobs;
    {
        std::lock_guard<std::mutex> lk(s_metaImportMtx);
        jobs = std::move(s_metaImportQueue);
        s_metaImportQueue.clear();
    }
    auto& ctx = editorCtx();
    for (auto& j : jobs) {
        fcp::FcpMetadataItem it;
        it.name = std::move(j.name);
        // 扩展名自动识别音频格式(无类型选择UI)
        it.type = metaExtIsAudio(j.ext) ? "audio" : "binary";
        it.data = std::move(j.bytes);
        // 帧级导入(target图层存活校验 — 图层可能在导入期间被删除/合并)
        if (j.target) {
            bool alive = false;
            for (auto& l : ctx.layers)
                if (l.get() == j.target) { alive = true; break; }
            if (alive) {
                j.target->frameMetadata.push_back(std::move(it));
                ctx.metadataDirty = true;
                s_fileMetaUi.fileOpen = true;    // 展开目标类别(文件/文本文件按扩展名归类)
                s_fileMetaUi.textFileOpen = true;
                s_frameMetaUi.fileOpen = true;
                s_frameMetaUi.textFileOpen = true;
                g_viewer.showToast(_("帧元数据已导入"));
            } else {
                g_viewer.showToast(_("帧元数据导入失败: 图层已删除"));
            }
            continue;
        }
        ctx.metadataItems.push_back(std::move(it));
        ctx.metadataDirty = true;
        s_fileMetaUi.fileOpen = true;            // 添加时展开目标类别(文件/文本文件)
        s_fileMetaUi.textFileOpen = true;
        g_viewer.showToast(_("元数据已导入"));
    }
}

// 导出元数据条目到文件(二进制/音频)
static void exportMetadataItemToFile(const fcp::FcpMetadataItem& item) {
#ifdef _WIN32
    // 音频条目按其名称补常用音频扩展名过滤器; 二进制为任意文件
    // 初始目录=当前查看/编辑图片目录(主线程快照)
    std::string initDir = fileDialogInitialDir();
    fcc::threads::spawn("editor/save-dialog", [name = item.name, type = item.type, bytes = item.data, initDir]() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        wchar_t szFile[MAX_PATH] = L"";
        // 默认文件名=条目名(音频补.mp3)
        std::string defName = name;
        if (type == "audio" && defName.find('.') == std::string::npos) defName += ".mp3";
        MultiByteToWideChar(CP_UTF8, 0, defName.c_str(), -1, szFile, MAX_PATH);
        std::wstring initDirW;
        if (!initDir.empty()) {
            int wl = MultiByteToWideChar(CP_UTF8, 0, initDir.c_str(), -1, nullptr, 0);
            if (wl > 1) { initDirW.resize(wl - 1);
                MultiByteToWideChar(CP_UTF8, 0, initDir.c_str(), -1, initDirW.data(), wl); }
        }
        OPENFILENAMEW ofn = {};
        ofn.lStructSize = sizeof(ofn);
        ofn.lpstrFile = szFile;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrInitialDir = initDirW.empty() ? nullptr : initDirW.c_str();
        ofn.lpstrFilter = (type == "audio")
            ? L"音频文件\0*.mp3;*.flac;*.wav;*.ogg;*.oga;*.m4a;*.aac;*.opus;*.wma;*.ape;*.mka;*.aiff;*.aif;*.amr;*.mid;*.midi;*.ac3;*.dts;*.alac;*.caf;*.cue\0所有文件\0*.*\0"
            : L"所有文件\0*.*\0";
        ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
        if (GetSaveFileNameW(&ofn)) {
            int len = WideCharToMultiByte(CP_UTF8, 0, szFile, -1, nullptr, 0, nullptr, nullptr);
            std::string utf8Path(len > 0 ? len - 1 : 0, '\0');
            if (len > 1) WideCharToMultiByte(CP_UTF8, 0, szFile, -1, utf8Path.data(), len, nullptr, nullptr);
            std::ofstream f(fs::u8path(utf8Path), std::ios::binary | std::ios::trunc);
            if (f) {
                f.write((const char*)bytes.data(), bytes.size());
                f.flush();
            }
        }
        CoUninitialize();
    });   // #3115: 命名注册（模态对话框线程；未结束则退出屏障超时detach）
#else
    (void)item;
#endif
}

// ── 调光调色/滤镜/美颜 共享渲染 (编辑器工具面板与图片参数面板共用, 唯一实现) ──
// onAdjust: 任意参数值变化(滑条/恢复)后回调; headerFlags: CollapsingHeader附加flags
// showApply: 各分类底部"应用"烘焙按钮(仅编辑器工具面板)

// 共用小组件: "恢复默认"按钮(子组标题行右侧贴右缘) + 滑条行(值真实变化时回调)
// 按钮位置按文字实测宽度贴右缘(宽度纳入布局计算, 长文字不截断);
// 只能放body内的文字标签行——放折叠条header行会被其命中区吞掉点击(#13156/#13590)
template <typename F>
static void adjResetBtn(const char* label, const std::function<void()>& onAdjust,
                        F&& resetVals){
    const char* txt = _("恢复默认");
    float btnW = ImGui::CalcTextSize(txt).x + ImGui::GetStyle().FramePadding.x * 2.0f;
    ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - btnW);
    ImGui::PushID(label);
    if(ImGui::SmallButton(txt)){
        resetVals();
        onAdjust();
    }
    ImGui::PopID();
}
static void adjSliderRow(const char* id,float* v,float mn,float mx,
                         const char* label,const std::function<void()>& onAdjust){
    if(sliderRow(id,v,mn,mx,label))
        onAdjust();
}

void renderToneSection(EditorAdjustData& adj,
                       const std::function<void()>& onAdjust,
                       bool showApply,
                       int headerFlags) {
    if(ImGui::CollapsingHeader(_("调光调色"), headerFlags)){
        ImGui::Separator();ImGui::Text("%s",_("HDR"));
        // 类别唯一"恢复默认"(#13590): 保留首个子组行位置, 一次重置调光调色全部参数
        adjResetBtn("reset_tone_all",onAdjust,[&](){
            adj.hdr_exposure=0;adj.hdr_highlight=0;adj.hdr_shadow=0;
            adj.bc_brightness=0;adj.bc_contrast=0;
            adj.hsl_hue=0;adj.hsl_saturation=0;adj.hsl_lightness=0;
            adj.levels_black=0;adj.levels_white=255;adj.levels_gamma=1.0f;
            adj.cb_temp=0;adj.cb_tint=0;
        });
        adjSliderRow("##hexp",&adj.hdr_exposure,-2,2,_("曝光"),onAdjust);
        adjSliderRow("##hhl",&adj.hdr_highlight,0,100,_("高光"),onAdjust);
        adjSliderRow("##hsh",&adj.hdr_shadow,0,100,_("阴影"),onAdjust);
        ImGui::Separator();ImGui::Text("%s",_("亮度/对比度"));
        adjSliderRow("##sb",&adj.bc_brightness,-100,100,_("亮度"),onAdjust);
        adjSliderRow("##sc",&adj.bc_contrast,-100,100,_("对比度"),onAdjust);
        ImGui::Separator();ImGui::Text("%s",_("色相/饱和度"));
        adjSliderRow("##sh",&adj.hsl_hue,-180,180,_("色相"),onAdjust);
        adjSliderRow("##ss",&adj.hsl_saturation,-100,100,_("饱和度"),onAdjust);
        adjSliderRow("##sl",&adj.hsl_lightness,-100,100,_("明度"),onAdjust);
        ImGui::Separator();ImGui::Text("%s",_("色阶"));
        adjSliderRow("##sbp",&adj.levels_black,0,254,_("黑场"),onAdjust);
        adjSliderRow("##swp",&adj.levels_white,adj.levels_black+1,255,_("白场"),onAdjust);
        adjSliderRow("##sgamma",&adj.levels_gamma,0.1f,9.99f,_("Gamma"),onAdjust);
        ImGui::Separator();ImGui::Text("%s",_("色彩平衡"));
        adjSliderRow("##stemp",&adj.cb_temp,-100,100,_("色温"),onAdjust);
        adjSliderRow("##stint",&adj.cb_tint,-100,100,_("色调"),onAdjust);
        if(showApply){
            // 底部"应用": 调光调色效果烘焙到图片像素, 调光调色恢复默认(滤镜/美颜保持)
            ImGui::Separator();
            if(ImGui::Button(_("应用##EdToneApply"),ImVec2(-1,0)))
                editorBakeTone();
        }
    }
}

// 滤镜分类渲染 (onAdjust见上; showApply: 底部"应用"烘焙按钮, 仅编辑器)
void renderFilterSection(EditorAdjustData& adj,
                         const std::function<void()>& onAdjust,
                         bool showApply,
                         int headerFlags) {
    if(ImGui::CollapsingHeader(_("滤镜"), headerFlags)){
        ImGui::Separator();ImGui::Text("%s",_("高斯模糊"));
        // 类别唯一"恢复默认"(#13590): 保留首个子组行位置, 一次重置滤镜全部参数
        adjResetBtn("reset_filter_all",onAdjust,[&](){
            adj.blur_radius=0;adj.sharpen_amount=0;adj.noise_amount=0;
            adj.vignette_amount=0;adj.vignette_size=1;
            adj.film_amount=0;adj.vintage_amount=0;adj.scratch_seed=0;
        });
        adjSliderRow("##blurR",&adj.blur_radius,0.1f,50,_("半径"),onAdjust);
        ImGui::Separator();ImGui::Text("%s",_("锐化"));
        adjSliderRow("##sharpA",&adj.sharpen_amount,0,5,_("锐化量"),onAdjust);
        ImGui::Separator();ImGui::Text("%s",_("噪点"));
        adjSliderRow("##noiseA",&adj.noise_amount,0,1,_("噪点量"),onAdjust);
        ImGui::Separator();ImGui::Text("%s",_("暗角"));
        adjSliderRow("##vigA",&adj.vignette_amount,0,2,_("强度"),onAdjust);
        adjSliderRow("##vigS",&adj.vignette_size,0.f,1.f,_("大小"),onAdjust);
        ImGui::Separator();ImGui::Text("%s",_("胶片效果"));
        adjSliderRow("##filmA",&adj.film_amount,0,1,_("强度"),onAdjust);
        ImGui::Separator();ImGui::Text("%s",_("复古效果"));
        adjSliderRow("##vintageA",&adj.vintage_amount,0,1,_("强度"),onAdjust);
        if(showApply){
            // 底部"应用": 滤镜效果烘焙到图片像素, 滤镜恢复默认(调光调色/美颜保持)
            ImGui::Separator();
            if(ImGui::Button(_("应用##EdFilterApply"),ImVec2(-1,0)))
                editorBakeFilters();
        }
    }
}

void renderBeautySection(EditorAdjustData& adj,
                         const std::function<void()>& onAdjust,
                         bool showApply,
                         int headerFlags) {
    if(ImGui::CollapsingHeader(_("美颜"), headerFlags)){
        ImGui::Separator();ImGui::Text("%s",_("磨皮"));
        // 类别唯一"恢复默认"(#13590): 保留首个子组行位置, 一次重置美颜全部参数
        adjResetBtn("reset_beauty_all",onAdjust,[&](){
            adj.beauty_smooth=0;adj.beauty_whiten=0;adj.beauty_redden=0;
            adj.beauty_sharpen=0;adj.beauty_eye_brighten=0;
        });
        adjSliderRow("##bsmooth",&adj.beauty_smooth,0.f,1.f,_("强度"),onAdjust);
        ImGui::Separator();ImGui::Text("%s",_("美白"));
        adjSliderRow("##bwhiten",&adj.beauty_whiten,0.f,1.f,_("强度"),onAdjust);
        ImGui::Separator();ImGui::Text("%s",_("红润"));
        adjSliderRow("##bredden",&adj.beauty_redden,0.f,1.f,_("强度"),onAdjust);
        ImGui::Separator();ImGui::Text("%s",_("锐化"));
        adjSliderRow("##bsharp",&adj.beauty_sharpen,0.f,1.f,_("强度"),onAdjust);
        ImGui::Separator();ImGui::Text("%s",_("亮眼"));
        adjSliderRow("##beye",&adj.beauty_eye_brighten,0.f,1.f,_("强度"),onAdjust);
        if(showApply){
            // 底部"应用": 美颜效果烘焙到图片像素, 美颜恢复默认(调光调色/滤镜保持)
            ImGui::Separator();
            if(ImGui::Button(_("应用##EdBeautyApply"),ImVec2(-1,0)))
                editorBakeBeauty();
        }
    }
}

// ============================================================================
// 画布设置"应用" (#2531): 全图层适配新画布尺寸 (UI按钮与RPC共用)
// scaleOriginal=true → GPU Lanczos3高质量重采样(纯GPU管线, 抗振铃+预乘alpha);
// false → 九宫格锚点平移/裁剪。两阶段: 先全部重采样成功→统一提交(原子,
// shader未就绪时零修改返回0, 调用方pending重试)
// ============================================================================
int editorApplyCanvasResize(int nw,int nh,bool scaleOriginal,int anchorCol,int anchorRow){
    auto&ctx2=editorCtx();
    nw=std::max(1,nw);nh=std::max(1,nh);
    int oldW=ctx2.canvasW,oldH=ctx2.canvasH;
    // 背景层像素可能在GPU调色纹理中(pixels脱节) — 重采样前同步,
    // 否则读到的pixels是进入编辑器时的原始像素, 调色结果丢失
    Layer*bg=ctx2.layers.empty()?nullptr:ctx2.layers[0].get();
    if(bg) editorSyncGpuPixels();

    // ---- 阶段1: 预计算所有图层新内容 (GPU失败→零修改返回) ----
    struct ResizedLayer {
        std::vector<uint8_t> pixels;   // 普通层新像素(空=提交全透明)
        std::vector<uint8_t> mask;     // mask/curve层新eraseMask(空=提交全零)
        bool isMaskLayer=false;
        bool hasContent=false;         // mask/curve层: 是否有eraseMask
    };
    std::vector<ResizedLayer> results(ctx2.layers.size());
    for(size_t li=0;li<ctx2.layers.size();li++){
        auto&l=ctx2.layers[li];
        ResizedLayer&R=results[li];
        R.isMaskLayer=(l->isMaskLayer||l->isCurveLayer);
        if(R.isMaskLayer){
            R.hasContent=l->hasEraseMask()&&l->eraseMask.size()==(size_t)l->w*l->h;
            if(!R.hasContent)continue;
            if(scaleOriginal){
                int rc=editorGpuResizeMask(l->eraseMask.data(),l->w,l->h,nw,nh,R.mask);
                if(rc<=0)return rc; // 全或无: shader未就绪(0)/硬失败(-1)
            }else{
                // 锚点路径: mask与像素同规则平移/裁剪
                int ow=l->w,oh=l->h;
                int dxs=0,dys=0,dxd=0,dyd=0;
                if(ow<=nw){ if(anchorCol==0)dxd=0; else if(anchorCol==1)dxd=(nw-ow)/2; else dxd=nw-ow; }
                else { if(anchorCol==0)dxs=0; else if(anchorCol==1)dxs=(ow-nw)/2; else dxs=ow-nw; }
                if(oh<=nh){ if(anchorRow==0)dyd=0; else if(anchorRow==1)dyd=(nh-oh)/2; else dyd=nh-oh; }
                else { if(anchorRow==0)dys=0; else if(anchorRow==1)dys=(oh-nh)/2; else dys=oh-nh; }
                int cw3=std::min(ow-dxs,nw-dxd),ch3=std::min(oh-dys,nh-dyd);
                R.mask.assign((size_t)nw*nh,0);
                for(int y=0;y<ch3;y++)if(cw3>0)
                    memcpy(R.mask.data()+(size_t)(y+dyd)*nw+dxd,
                           l->eraseMask.data()+(size_t)(y+dys)*ow+dxs,(size_t)cw3);
            }
        }else{
            if(scaleOriginal){
                if(l->w>0&&l->h>0&&(size_t)l->w*l->h*4==l->pixels.size()){
                    int rc=editorGpuResizeRGBA(l->pixels.data(),l->w,l->h,nw,nh,R.pixels);
                    if(rc<=0)return rc;
                } // 源无效 → 留空(提交全透明), 与旧行为一致
            }else{
                // 锚点方向: anchorCol/Row定义原图在新画布中的位置
                // 放大: 在锚点方向添加空间; 缩小: 从非锚点方向删除像素
                int dstX=0,dstY=0,srcX=0,srcY=0;
                if(l->w<=nw){
                    if(anchorCol==0)dstX=0;
                    else if(anchorCol==1)dstX=(nw-l->w)/2;
                    else dstX=nw-l->w;
                    srcX=0;
                } else {
                    if(anchorCol==0)srcX=0;
                    else if(anchorCol==1)srcX=(l->w-nw)/2;
                    else srcX=l->w-nw;
                    dstX=0;
                }
                if(l->h<=nh){
                    if(anchorRow==0)dstY=0;
                    else if(anchorRow==1)dstY=(nh-l->h)/2;
                    else dstY=nh-l->h;
                    srcY=0;
                } else {
                    if(anchorRow==0)srcY=0;
                    else if(anchorRow==1)srcY=(l->h-nh)/2;
                    else srcY=l->h-nh;
                    dstY=0;
                }
                int cw2=std::min(l->w-srcX,nw-dstX),ch2=std::min(l->h-srcY,nh-dstY);
                R.pixels.assign((size_t)nw*nh*4,0);
                for(int y=0;y<ch2;y++){
                    int copyW=std::min(cw2,nw-dstX);
                    if(copyW>0&&l->rowPtr(y+srcY))
                        memcpy(R.pixels.data()+((size_t)(y+dstY)*nw+dstX)*4,
                               l->rowPtr(y+srcY)+srcX*4,copyW*4);
                }
            }
        }
    }

    // ---- 阶段2: 统一提交 (无失败路径) ----
    for(size_t li=0;li<ctx2.layers.size();li++){
        auto&l=ctx2.layers[li];
        ResizedLayer&R=results[li];
        if(R.isMaskLayer){
            // (#2841) 矢量数据跟随画布几何: 锚点/渐变控制点归一化, 边线粗细=画布像素直径
            if(l->isCurveLayer){
                if(scaleOriginal){
                    // 缩放原图: 锚点归一化不动(跟随画布拉伸=与原图重采样一致),
                    // 线宽按几何平均比例缩放(等比时精确, 非等比面积守恒)
                    float k=std::sqrt(((float)nw/(float)oldW)*((float)nh/(float)oldH));
                    for(auto&st:l->curveStyles)st.size*=k;
                }else{
                    // 锚点模式: 原图像素按九宫格平移, 锚点/渐变控制点同规则重映射
                    int dxs2=0,dys2=0,dxd2=0,dyd2=0;
                    if(oldW<=nw){ if(anchorCol==0)dxd2=0; else if(anchorCol==1)dxd2=(nw-oldW)/2; else dxd2=nw-oldW; }
                    else { if(anchorCol==0)dxs2=0; else if(anchorCol==1)dxs2=(oldW-nw)/2; else dxs2=oldW-nw; }
                    if(oldH<=nh){ if(anchorRow==0)dyd2=0; else if(anchorRow==1)dyd2=(nh-oldH)/2; else dyd2=nh-oldH; }
                    else { if(anchorRow==0)dys2=0; else if(anchorRow==1)dys2=(oldH-nh)/2; else dys2=oldH-nh; }
                    float mx=(float)(dxd2-dxs2),my=(float)(dyd2-dys2);
                    auto remap=[&](float&u,float&v){
                        u=(u*(float)oldW+mx)/(float)nw;
                        v=(v*(float)oldH+my)/(float)nh;
                    };
                    for(auto&ca:l->curveAnchors)for(auto&pt:ca)remap(pt.x,pt.y);
                    for(auto&st:l->curveStyles){remap(st.gx1,st.gy1);remap(st.gx2,st.gy2);}
                }
            }
            if(!R.hasContent){
                l->w=nw;l->h=nh;l->texDirty=true;l->releaseTexture();l->assignNewHistId();
                continue;
            }
            if(R.mask.empty())l->eraseMask.assign((size_t)nw*nh,0);
            else l->eraseMask=std::move(R.mask);
            l->w=nw;l->h=nh;l->texDirty=true;l->maskTexDirty=true;
            l->invalidateDirtyRect();l->invalidateMaskDirtyRect();
            l->releaseTexture();l->assignNewHistId();
            continue;
        }
        if(R.pixels.empty())l->pixels.assign((size_t)nw*nh*4,0);
        else l->pixels=std::move(R.pixels);
        l->w=nw;l->h=nh;l->texDirty=true;l->releaseTexture();
        l->invalidateDirtyRect();l->markFullChange();
        // 画布尺寸变化: 层尺寸改变 → 新身份(全图变化), undo用全量路径
        l->assignNewHistId();
    }
    ctx2.canvasW=nw;ctx2.canvasH=nh;ctx2.selection.reset(nw,nh);
    // (#2778) 显示区跟随: 编辑器画布显示尺寸=g_viewer.baseW/baseH*scale(与canvasW无关,
    // 见syncEditorViewFromViewer), resize后若不同步, 显示矩形仍是旧画布的适配尺寸,
    // 实际显示大小与画布大小不匹配(宽高比不同时还会非均匀拉伸)。
    // 按新画布重新fit(calcBaseSize重算基准)并复位缩放/平移居中;
    // 退出编辑器时exitEditor→showImage会按文件重新适配, 此处改动无泄漏
    g_viewer.calcBaseSize(nw, nh);
    g_viewer.scale = g_viewer.targetScale = 1.0f;
    g_viewer.offsetX = g_viewer.offsetY = 0;
    g_viewer.targetOffsetX = g_viewer.targetOffsetY = 0;
    g_viewer.zoomAnimating = false;
    g_viewer.offsetAnimating = false;
    g_viewer.needsUpdate=true;
    // 画布像素变了但GPU调色基线还是旧尺寸 — 强制下帧重建基线
    ctx2.markDirty();
    // (#2841) 锚点/线宽已随画布几何变换: overlay重建 + eraseMask/选区从锚点权威重建
    // (锚点=唯一权威, 与看图侧renderer同口径; 重采样/平移的旧mask弃用)
    syncOverlayFromCurveLayers();
    pushHistorySnapshot();
    // (#2893) 尺寸动态 → 稳定身份键
    g_viewer.showToast(std::string(_("画布已应用: ")) + std::to_string(oldW) + "x" + std::to_string(oldH) + " → " + std::to_string(nw) + "x" + std::to_string(nh),
                       g_config.toastDuration, kToastColDefault, "画布已应用");
    dbgPrint("[editor#2531] 画布应用(GPU Lanczos3): %dx%d → %dx%d scale=%d anchor=(%d,%d) layers=%zu\n",
             oldW,oldH,nw,nh,(int)scaleOriginal,anchorCol,anchorRow,ctx2.layers.size());
    return 1;
}

static void renderInlinePanels(){
    auto&ctx=editorCtx();

    // GPU调光调色 pipeline 已移到 editorPreRenderAdjust() (在GPU渲染前调用)
    // 此处仅负责UI控件渲染

    // 调光调色/滤镜/美颜 (需求#2734-6): 参数为图层数据, 绑定到选中的未锁定像素图层
    // 显示值取首个选中层; 修改写入选中的所有图层; 释放鼠标时一次undo快照
    static bool s_adjUITouched=false;
    {
        auto adjTargets=ctx.collectPaintTargets();
        if(!adjTargets.empty()){
            ctx.adjustData=adjTargets[0]->adjust;
            auto applyAdj=[&](){
                // (#2749) 修改范围来源 = 当前选中的线框/蒙版图层(可多个, 并集);
                // 无此类选中 → 不限制范围。链接随图层数据落盘(fcc_adjust_mask)
                if(!ctx.adjustData.isDefault()){
                    std::vector<uint32_t> links;
                    for(int i:ctx.getSelectedIndices()){
                        if(i<0||i>=(int)ctx.layers.size())continue;
                        Layer*ml=ctx.layers[i].get();
                        if(ml&&(ml->isMaskLayer||ml->isCurveLayer)&&ml->histId)
                            links.push_back(ml->histId);
                    }
                    ctx.adjustData.maskLinks=links;
                } else {
                    ctx.adjustData.maskLinks.clear();   // 参数全默认: 无范围语义
                }
                for(Layer*tl:adjTargets){
                    tl->adjust=ctx.adjustData;
                    tl->adjust.hasData=!ctx.adjustData.isDefault();
                }
                // 参数变更(未烘焙到像素)也是未保存修改: 持久化在图层数据,
                // 置dirty→退出提示保存, 随图层元数据(fcc_adjust)落盘
                ctx.markDirty();
                s_adjUITouched=true;
            };
            // (#2763) 调节调光调色/滤镜(含复古效果)参数期间: 画布临时隐藏选中的蒙版层,
            // 释放鼠标即恢复; 美颜参数不在需求范围内, 不隐藏
            auto applyAdjHideMask=[&](){
                ctx.adjustUIHideMask=true;
                applyAdj();
            };
            renderToneSection(ctx.adjustData,applyAdjHideMask);
            renderFilterSection(ctx.adjustData,applyAdjHideMask);
            renderBeautySection(ctx.adjustData,applyAdj);
        } else {
            // 无选中像素图层: 控件渲染但修改不落地
            renderToneSection(ctx.adjustData,[&](){});
            renderFilterSection(ctx.adjustData,[&](){});
            renderBeautySection(ctx.adjustData,[&](){});
        }
        // 滑块编辑会话结束(释放鼠标)→一次undo快照 (需求#2734-11)
        if(s_adjUITouched&&ImGui::IsMouseReleased(ImGuiMouseButton_Left)){
            s_adjUITouched=false;
            ctx.adjustUIHideMask=false;   // (#2763) 恢复选中蒙版层的画布叠加显示
            pushHistorySnapshot();
        }
    }
    // GPU调光调色已移到 editorPreRenderAdjust() (在GPU渲染前调用)
    // ── 画布设置 ──
    if(ImGui::CollapsingHeader(_("画布设置"))){
        auto&ctx2=editorCtx();
        static int sw=0,sh=0;
        if(sw==0){sw=ctx2.canvasW;sh=ctx2.canvasH;}
        static bool keepAspect=true;
        static bool scaleOriginal=false;
        static int anchorCol=1, anchorRow=1;

        ImGui::Text("%s",_("宽度"));ImGui::SetNextItemWidth(-1);
        if(ImGui::InputInt("##cw",&sw)){
            if(keepAspect&&ctx2.canvasW>0){sh=std::max(1,(int)std::round((float)sw*ctx2.canvasH/ctx2.canvasW));}
        }
        ImGui::Text("%s",_("高度"));ImGui::SetNextItemWidth(-1);
        if(ImGui::InputInt("##ch",&sh)){
            if(keepAspect&&ctx2.canvasH>0){sw=std::max(1,(int)std::round((float)sh*ctx2.canvasW/ctx2.canvasH));}
        }
        // 缩放比例滑动条(#2778): 宽度/高度两条独立比例, 以当前画布尺寸为基准;
        // 每帧由sw/sh反算显示 → 宽高输入框修改时滑条跟随(双向联动);
        // 拖动/微调反向更新输入框; 保持宽高比勾选时两滑条联动(等比跟随,
        // 与输入框联动同口径)。统一滑条风格(< > 微调+右侧标签), 0.1%步进
        {
            float pw=(ctx2.canvasW>0)?(float)sw*100.f/(float)ctx2.canvasW:100.f;
            float ph=(ctx2.canvasH>0)?(float)sh*100.f/(float)ctx2.canvasH:100.f;
            pw=std::clamp(pw,1.f,800.f); ph=std::clamp(ph,1.f,800.f);
            float pwPrev=pw,phPrev=ph;
            uisl::Opts o;
            o.fmt="%.1f%%";
            o.step=0.1f;   // 微调步进0.1%(uisl归整为步进倍数)
            o.useItemWidth=false;
            o.labelW=s_sliderLabelW>0?s_sliderLabelW:-1.f;   // 标签列宽与其他滑条对齐
            o.labelPad=8.f;
            o.shown=_("宽度比例");
            uisl::sliderFloat("##cspw",&pw,1.f,800.f,o);
            o.shown=_("高度比例");
            uisl::sliderFloat("##csph",&ph,1.f,800.f,o);
            // 比例→像素: 画布尺寸小时 0.1% 不足1px, lround 回到原值 → 微调按钮
            // "按下无效" (#14296)。按调节方向保底 ±1px, 每按一次必有可见变化。
            auto ratioToPx=[&](int base,int cur,float prev,float now){
                int n=std::max(1,(int)std::lround((float)base*now/100.f));
                if(n==cur&&now!=prev)n=std::max(1,cur+(now>prev?1:-1));
                return n;
            };
            if(std::abs(pw-pwPrev)>0.001f){
                sw=ratioToPx(ctx2.canvasW,sw,pwPrev,pw);
                if(keepAspect&&ctx2.canvasW>0)
                    sh=std::max(1,(int)std::lround((float)sw*ctx2.canvasH/ctx2.canvasW));
            }else if(std::abs(ph-phPrev)>0.001f){
                sh=ratioToPx(ctx2.canvasH,sh,phPrev,ph);
                if(keepAspect&&ctx2.canvasH>0)
                    sw=std::max(1,(int)std::lround((float)sh*ctx2.canvasW/ctx2.canvasH));
            }
        }
        // 左侧文字"扩展方向" + 九宫格 + 右侧保持宽高比/缩放原图
        {
            float cellSize=13.8f;
            float gridGap=2.3f;
            float gridW=3*cellSize+2*gridGap;
            const char* dirLabel=_("原图位置");
            float labelW=ImGui::CalcTextSize(dirLabel).x+8.f;
            ImVec2 gridStart=ImGui::GetCursorScreenPos();
            ImDrawList*dl=ImGui::GetWindowDrawList();
            // 左侧文字: 垂直居中与九宫格中间格对齐
            float midRowCenterY=gridStart.y+cellSize+gridGap+cellSize*0.5f;
            float labelY=midRowCenterY-ImGui::GetTextLineHeight()*0.5f;
            ImGui::SetCursorScreenPos({gridStart.x, labelY});
            ImGui::Text("%s",dirLabel);
            // 九宫格向右偏移labelW
            float gridX=gridStart.x+labelW;
            // 九宫格: 高亮格=当前图片中心, 其他格=扩展/删除方向
            for(int r=0;r<3;r++){
                for(int c=0;c<3;c++){
                    float x=gridX+c*(cellSize+gridGap), y=gridStart.y+r*(cellSize+gridGap);
                    if(r==0&&c==0){ImGui::SetCursorScreenPos({x,y});}
                    else if(c>0){ImGui::SameLine(0,gridGap);ImGui::SetCursorScreenPos({x,y});}
                    else{ImGui::SetCursorScreenPos({x,y});}
                    int cellId=r*3+c+1;
                    ImGui::PushID(cellId);
                    bool isAnchor=(anchorCol==c&&anchorRow==r);
                    if(isAnchor)ImGui::PushStyleColor(ImGuiCol_Button,ImVec4(0.3f,0.55f,0.86f,0.9f));
                    if(ImGui::Button("##anc",ImVec2(cellSize,cellSize))){anchorCol=c;anchorRow=r;}
                    if(isAnchor)ImGui::PopStyleColor();
                    // 高亮格: 中心白色方块(代表当前图片)
                    float ccx=x+cellSize*0.5f, ccy=y+cellSize*0.5f;
                    if(isAnchor){
                        dl->AddRectFilled({ccx-3,ccy-3},{ccx+3,ccy+3},IM_COL32(255,255,255,220));
                    }
                    ImGui::PopID();
                }
            }
            // 右侧: 保持宽高比 + 缩放原图 (间隔20px)
            float rightX=gridX+gridW+20.f;
            ImGui::SetCursorScreenPos({rightX, gridStart.y});
            ImGui::Checkbox(_("保持宽高比"),&keepAspect);
            ImGui::SetCursorScreenPos({rightX, gridStart.y+ImGui::GetFrameHeight()+4});
            ImGui::Checkbox(_("缩放原图"),&scaleOriginal);
            // 移动光标到九宫格下方
            ImGui::SetCursorScreenPos({gridStart.x,gridStart.y+3*(cellSize+gridGap)+4});
        }

        ImGui::Separator();
        if(ImGui::Button(_("应用##EdCanvasApply"),ImVec2(-1,0))){
            int nw=std::max(1,sw),nh=std::max(1,sh);
            int rc=editorApplyCanvasResize(nw,nh,scaleOriginal,anchorCol,anchorRow);
            if(rc==1){
                // 成功(toast/历史/脏标记在函数内完成)
            }else if(rc==0){
                // GPU重采样shader后台编译中 → 挂起pending, 面板每帧自动重试
                s_canvasApplyPending.valid=true;
                s_canvasApplyPending.nw=nw;s_canvasApplyPending.nh=nh;
                s_canvasApplyPending.scale=scaleOriginal;
                s_canvasApplyPending.ac=anchorCol;s_canvasApplyPending.ar=anchorRow;
                g_viewer.showToast(_("GPU缩放着色器准备中, 即将自动应用..."));
            }else{
                g_viewer.showToast(_("画布应用失败: GPU资源不足或尺寸超限"));
            }
        }
        // pending重试: shader后台编译完成后自动应用(通常1-2帧)
        if(s_canvasApplyPending.valid){
            int rc=editorApplyCanvasResize(s_canvasApplyPending.nw,s_canvasApplyPending.nh,
                                           s_canvasApplyPending.scale,
                                           s_canvasApplyPending.ac,s_canvasApplyPending.ar);
            if(rc==1)s_canvasApplyPending.valid=false;
            else if(rc<0){ // 硬失败: 放弃并提示(不留死循环)
                s_canvasApplyPending.valid=false;
                g_viewer.showToast(_("画布应用失败: GPU资源不足或尺寸超限"));
            }
        }
        // ── 画布旋转/翻转 (#2957 #15067/#15125): 只写文档标记, 像素/矢量不变换,
        // 渲染时 GPU 旋转/翻转。与快捷键同一入口(R / Shift+H) — 旧烘焙版在数据
        // 空间镜像, 画布已旋转90°/270°时显示表现为上下镜像(=垂直翻转)故弃用 ──
        // (#3070 F7) 统一按钮行(等宽+自动预留n个间距+i18n, 替代裸 avail+SameLine)
        const char* const rfLabels[]{"旋转90度","水平翻转##EdFlipCanvas"};
        switch(uisl::buttonRow(rfLabels,2)){
            case 0: editor::editorCanvasRotateCW(); break;
            case 1: editor::editorCanvasFlipH(); break;  // 当前显示画面左右镜像(共轭折算)
            default: break;
        }
    }
    // ── 元数据类别(文件级) — 添加/编辑/删除元数据条目(文本/二进制/音频) ──
    // (#15387) textEditIdx>=0(编辑按钮/rpc meta.edit)或内部条目编辑面板打开时强制展开
    // 本折叠头: CollapsingHeader状态存window storage, 折叠时列表不渲染→弹出面板不渲染
    // (#15457) rpc metaHeader=1/0 可显式展开/收起(自动化截图验收用)
    if(s_fileMetaUi.textEditIdx >= 0 || !s_fileMetaUi.intWinName.empty())
        ImGui::GetStateStorage()->SetBool(ImGui::GetID(_("元数据")), true);
    else if(s_fileMetaUi.headerForce >= 0)
        ImGui::GetStateStorage()->SetBool(ImGui::GetID(_("元数据")), s_fileMetaUi.headerForce != 0);
    if(ImGui::CollapsingHeader(_("元数据"))){
        // 说明文字
        renderMetadataItemsList(ctx, ctx.metadataItems, s_fileMetaUi, nullptr);
    }
    // AI编辑功能未实现, 不显示
}

// ============================================================================
// 元数据列表通用渲染 — 文件级面板(renderInlinePanels)与
// 帧级面板(renderToolPanel动画设置内"元数据项目")共用
// items: 条目容器(ctx.metadataItems或layer->frameMetadata)
// ui: 该面板的UI状态(添加行输入+条目编辑态, 文件级/帧级各一份)
// ownerLayer: 帧级目标图层(nullptr=文件级); 所有修改置ctx.metadataDirty
// ============================================================================
// (#15445/#15524风主令) 统一元数据条目行 UI — 用户条目与 .fcc 内部文本文件同一形式:
//   文件(音频/二进制) = [名称输入框][导出][删除]
//   文本 / 文本文件   = [名称输入框][编辑][导出][删除]
//   nameReadOnly=内部条目(名称不可改)。内容只在弹出文本编辑面板里改, 行内不放编辑框。
// 返回 false=该条目已被删除(调用方退出本轮)。
// ============================================================================
struct MetaRowView {
    std::string name;
    size_t size = 0;              // 内容字节数(tooltip)
    bool isText = false;          // 文本类 → 显示「编辑」
    bool nameReadOnly = false;    // 内部条目: 名称输入框只读
    bool editing = false;         // 该条目编辑面板已打开(tooltip 标记)
    const char* editTip = nullptr;    // 「编辑」tooltip(空=默认文案)
    const char* deleteTip = nullptr;  // 「删除」tooltip(空=默认文案)
};

static bool renderMetaRow(const MetaRowView& rv,
                          const std::function<void(const char*)>& onRename,
                          const std::function<void()>& onEdit,
                          const std::function<void()>& onExport,
                          const std::function<void()>& onDelete) {
    ImGuiStyle& st = ImGui::GetStyle();
    const float pad = st.FramePadding.x * 2;
    const float gap = st.ItemSpacing.x;
    float delBtnW = ImGui::CalcTextSize(_("删除")).x + pad;
    float expBtnW = ImGui::CalcTextSize(_("导出")).x + pad;
    float edBtnW  = rv.isText ? ImGui::CalcTextSize(_("编辑")).x + pad : 0.f;
    // 按钮组总宽(含间距) → 名称输入框占剩余宽度, 按钮组贴容器右缘同一行
    const float btnsW = expBtnW + delBtnW + (rv.isText ? edBtnW + gap * 2 : gap);
    ImGui::SetNextItemWidth(ImMax(uiPx(120), ImGui::GetContentRegionAvail().x - btnsW - gap));
    char nameBuf[256];
    size_t nbLen = rv.name.size() < 255 ? rv.name.size() : 255;
    memcpy(nameBuf, rv.name.c_str(), nbLen); nameBuf[nbLen] = 0;
    if (rv.nameReadOnly) {
        // 内部条目名称只读: 压暗底色 + 禁用文字色, 视觉上与可编辑名称区分
        const ImVec4& fb = ImGui::GetStyle().Colors[ImGuiCol_FrameBg];
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(fb.x, fb.y, fb.z, fb.w * 0.55f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
        ImGui::InputText("##mname", nameBuf, sizeof(nameBuf), ImGuiInputTextFlags_ReadOnly);
        ImGui::PopStyleColor(2);
        if (ImGui::IsItemHovered()) uiTip("%s", _("内部条目名称不可修改"));
    } else if (ImGui::InputTextWithHint("##mname", _("名称"), nameBuf, sizeof(nameBuf))) {
        onRename(nameBuf);
    }
    // 非文本条目: 右键名称区导出(与显式「导出」按钮同入口)
    if (!rv.isText && ImGui::IsItemHovered() && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) onExport();
    if (!rv.isText && ImGui::IsItemHovered()) uiTip("%s", _("右键名称导出到文件"));
    ImGui::SameLine(0, gap);
    float remainW = ImGui::GetContentRegionAvail().x;
    if (remainW > btnsW) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + remainW - btnsW);
    if (rv.isText) {
        if (ImGui::SmallButton(_("编辑"))) onEdit();
        if (ImGui::IsItemHovered())
            uiTip("%s · %zu B", rv.editing ? _("(编辑中)")
                                           : (rv.editTip ? rv.editTip : _("弹出文本编辑面板(语法高亮/查找替换)")),
                  rv.size);
        ImGui::SameLine(0, gap);
    }
    if (ImGui::SmallButton(_("导出"))) onExport();
    if (ImGui::IsItemHovered()) uiTip("%s", _("导出为外部文件"));
    ImGui::SameLine(0, gap);
    if (ImGui::SmallButton(_("删除"))) { onDelete(); return false; }
    if (ImGui::IsItemHovered()) uiTip("%s", rv.deleteTip ? rv.deleteTip : _("删除该元数据条目"));
    return true;
}

// ============================================================================
// 元数据单条目渲染 — renderMetadataItemsList的两个分类内调用(统一行 UI)
// 返回false=条目已删除(调用方break, 下帧重绘)
// ============================================================================
static bool renderMetaItem(EditorContext& ctx, std::vector<fcp::FcpMetadataItem>& items,
                           MetaListUiState& ui, size_t mi) {
    auto& item = items[mi];
    ImGui::PushID((int)mi);

    MetaRowView rv;
    rv.name = item.name;
    rv.size = item.data.size();
    // 「编辑」适用于「文本」与「文本文件」两类(#15445/#15524: json/lua 等文件内容即文本)
    rv.isText = editorMetaCategoryOf(item.name, item.type) != 2;
    rv.editing = ui.textEditIdx == (int)mi;
    const bool keep = renderMetaRow(
        rv,
        [&](const char* nb) { item.name = nb; ctx.metadataDirty = true; },
        [&] { ui.textEditIdx = (int)mi; ui.winNeedFill = true; },   // 「编辑」→ 弹出专业面板(装载缓冲)
        [&] { exportMetadataItemToFile(item); },
        [&] {
            // 弹出编辑面板按条目下标打开: 删当前条目=关面板, 删其前条目=下标前移
            if (ui.textEditIdx == (int)mi) ui.textEditIdx = -1;
            else if (ui.textEditIdx > (int)mi) ui.textEditIdx--;
            items.erase(items.begin() + mi);
            ctx.metadataDirty = true;
        });

    // (#15387) startup.lua=内嵌启动脚本提示(说明文字, 非编辑控件; 条目已删则不引用)
    if (keep && item.isStartupScript()) {
        ImGui::TextWrapped("%s", _("此条目为内嵌启动脚本，打开文档时自动执行（可在设置中禁用）。"));
    }
    ImGui::PopID();
    return keep;
}

// ============================================================================
// (#15458/#15524风主令) .fcc 内部条目(".fcc.json"=图片参数/线框/粒子特效等,
// ".fcc.history.json"=撤销/重做历史) 是一种**文本文件**(容器内 json 文件), 因此归
// 「文本文件」类别: 名称只读的统一行条目([名称只读][编辑][导出][删除]), 与用户条目同形式。
// 「编辑」弹出专业文本面板并即时写回容器; 「删除」=清空该条目(writeFcp*("")
// =从容器移除条目)。全文按工程文件 mtime 刷新, 但面板持焦/有未落定改动时不重读
// (防覆盖用户编辑)。
// ============================================================================
static std::string s_intPath;              // 缓存所属工程路径
static long long s_intMtime = -1;          // 尺寸刷新键(工程 mtime)
static size_t s_intMetaSize = 0, s_intHistSize = 0;   // 条目内容字节数(行 tooltip)
static long long s_intViewMtime = -1;      // 编辑缓冲对应的 mtime(变化即重读)

// 内部条目全文: 上限 8MB(超出截断), 尾部填充字节(#3058 原位槽位更新按旧尺寸
// 补空格/NUL)不参与编辑/显示。
static std::string intEntryText(const std::string& path, const char* entryName) {
    std::string s = (strcmp(entryName, fcp::kFcpMetaEntry) == 0)
        ? fcp::loadFcpMetadata(path) : fcp::loadFcpHistory(path);
    constexpr size_t kEditCap = 8u << 20;
    if (s.size() > kEditCap) s.resize(kEditCap);
    while (!s.empty()) {
        const char c = s.back();
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\0') s.pop_back();
        else break;
    }
    return s;
}

// 「删除」内部条目 = 清空该条目(writeFcp*("")=从容器移除条目, #3058 overlay+去抖落盘)。
// UI 按钮与 rpc meta.panel deleteInternal 共用入口。
static void deleteInternalEntry(EditorContext& ctx, MetaListUiState& ui, const char* entryName) {
    const bool isMeta = strcmp(entryName, fcp::kFcpMetaEntry) == 0;
    if (ui.intWinName == entryName) {   // 面板正编辑该条目 → 关闭并丢弃缓冲
        ui.intWinName.clear();
        ui.intPanel.boundName.clear();
        ui.intDirty = false;
    }
    const bool okd = isMeta ? fcp::writeFcpMetadata(ctx.sourceImagePath, "")
                            : fcp::writeFcpHistory(ctx.sourceImagePath, "");
    if (okd) {
        if (isMeta) s_intMetaSize = 0; else s_intHistSize = 0;
        g_viewer.showToast(_("内部条目已删除"), 2.5);
    } else {
        g_viewer.showToast(_("内部条目删除失败"), 2.5);
    }
}

// (#15458) rpc meta.panel deleteInternal: 与「删除」按钮同路径清空内部条目。
bool editorMetaInternalDelete(const std::string& entryName) {
    auto& ctx = editorCtx();
    if (!fcp::isFccPath(ctx.sourceImagePath)) return false;
    if (entryName != fcp::kFcpMetaEntry && entryName != fcp::kFcpHistoryEntry) return false;
    deleteInternalEntry(ctx, s_fileMetaUi, entryName.c_str());
    return true;
}

// 内部条目统一行(在「文本」类别内、BeginDisabled(只读) 作用域下调用)。
static void renderInternalMetaRow(EditorContext& ctx, MetaListUiState& ui,
                                  const char* entryName, size_t size, long long mtimeNow) {
    ImGui::PushID(entryName);
    MetaRowView rv;
    rv.name = entryName;
    rv.size = size;
    rv.isText = true;              // 内部条目按文本处理(可弹出编辑面板)
    rv.nameReadOnly = true;        // 唯一区别: 名称只读
    rv.editing = ui.intWinName == entryName;
    rv.editTip = _("在文本编辑面板中编辑并即时写回容器");
    rv.deleteTip = _("清空该内部条目(从容器删除)");
    renderMetaRow(
        rv,
        [](const char*) {},        // 名称只读, 不会触发改名
        [&] {
            const std::string full = intEntryText(ctx.sourceImagePath, entryName);
            fillEditBuf(ui.intWinBuf, full.data(), full.size());
            ui.intWinName = entryName;
            ui.intPanel.boundName.clear();   // 强制按新条目复位面板状态
            s_intViewMtime = mtimeNow;
            ui.intDirty = false;
        },
        [&] {                      // 导出=重读全文落盘为外部文件
            fcp::FcpMetadataItem it;
            it.name = entryName;
            it.type = "text";
            const std::string full = intEntryText(ctx.sourceImagePath, entryName);
            it.data.assign(full.begin(), full.end());
            exportMetadataItemToFile(it);
        },
        [&] { deleteInternalEntry(ctx, ui, entryName); });
    ImGui::PopID();
}

// ============================================================================
// (#15457/#15458) 内部条目编辑面板(不随类别折叠消失; 本列表 PushID 作用域内)。
// 改动即时写回容器: writeFcpMetadata/writeFcpHistory(#3058 内存overlay+后台去抖落盘)。
// ============================================================================
static void renderInternalMetaPanel(EditorContext& ctx, MetaListUiState& ui, long long mtimeNow) {
    if (ui.intWinName.empty()) return;
    const bool isMetaEntry = strcmp(ui.intWinName.c_str(), fcp::kFcpMetaEntry) == 0;
    // 刷新: mtime 变化, 或未持焦/无脏位时每 0.5s 从 overlay 重读一次
    // (系统自动更新即时可见); 编辑中(持焦/有未落定改动)不重读, 防覆盖用户内容。
    static double s_intPollT = 0.0;
    const double nowT = ImGui::GetTime();
    if (!ui.intPanel.modified && !ui.intDirty &&
        (mtimeNow != s_intViewMtime || nowT - s_intPollT > 0.5)) {
        s_intPollT = nowT;
        const std::string full = intEntryText(ctx.sourceImagePath, ui.intWinName.c_str());
        fillEditBuf(ui.intWinBuf, full.data(), full.size());
        s_intViewMtime = mtimeNow;
        ui.intDirty = false;      // 缓冲与磁盘一致 → 无待写回改动
    }
    // 「保存」(#15478风主令): 写回容器(#3058 内存overlay+后台去抖落盘)并同步基准,
    // 状态栏"已修改"随之清零; 失败保留脏位(不自动重读覆盖用户内容)。
    auto saveNow = [&]() -> bool {
        const std::string text(ui.intWinBuf.empty() ? "" : ui.intWinBuf.data());
        const bool okw = isMetaEntry ? fcp::writeFcpMetadata(ctx.sourceImagePath, text)
                                     : fcp::writeFcpHistory(ctx.sourceImagePath, text);
        if (okw) {
            ui.intPanel.orig = text;
            if (isMetaEntry) s_intMetaSize = text.size();
            else s_intHistSize = text.size();
        }
        ui.intDirty = !okw;
        return okw;
    };
    codeedit::PanelCallbacks cb;
    cb.onExport = [&]() {      // 导出缓冲所见即所得(含尚未保存的改动)
        fcp::FcpMetadataItem it;
        it.name = ui.intWinName;
        it.type = "text";
        std::string text(ui.intWinBuf.empty() ? "" : ui.intWinBuf.data());
        it.data.assign(text.begin(), text.end());
        exportMetadataItemToFile(it);
    };
    cb.onImport = [&]() { importTextFileIntoBuf(ui.intWinBuf, ui.intPanel); };
    cb.onSave = [&]() {
        if (saveNow()) g_viewer.showToast(_("内部条目已保存"), 2.0);
        else g_viewer.showToast(_("保存失败: 容器写入排队失败"), 3.0);
    };
    ui.intPanel.edited = false;
    const bool keep = codeedit::EditorPanel("intEd", ui.intPanel, ui.intWinName,
                                            /*readOnly=*/false, ui.intWinBuf, cb);
    if (s_intSimPending) {   // rpc 模拟编辑(无键鼠验收): 写入缓冲并立即走同一条保存路径
        s_intSimPending = false;
        fillEditBuf(ui.intWinBuf, s_intSimText.data(), s_intSimText.size());
        ui.intPanel.edited = true;
        saveNow();
    }
    if (!keep) {
        ui.intWinName.clear();
        ui.intDirty = false;
        // 关闭面板(保存后或取消): 短促 flush 尽力落盘(后台去抖+退出兜底仍在);
        // waitMs 取小值避免系统持续排队元数据写入时卡主线程。
        fcp::flushFcpMetaWrites(250, ctx.sourceImagePath);
    }
}

// (#15478风主令) 「保存」自动化入口(rpc meta.panel save=1): 文本条目面板或内部条目面板
// 打开时写回宿主并关闭面板 — 与底部「保存」按钮同语义(无键鼠验收)。无面板打开→false。
bool editorMetaSavePanel() {
    auto& ctx = editorCtx();
    auto& st = s_fileMetaUi;
    if (st.textEditIdx >= 0 && st.textEditIdx < (int)ctx.metadataItems.size()) {
        auto& item = ctx.metadataItems[st.textEditIdx];
        const std::string nb(st.winBuf.empty() ? "" : st.winBuf.data());
        item.data.assign(nb.begin(), nb.end());
        st.winSynced = nb;
        ctx.metadataDirty = true;
        st.textEditIdx = -1;
        g_viewer.showToast(_("元数据条目已保存"), 2.0);
        return true;
    }
    if (!st.intWinName.empty()) {
        const bool isMeta = st.intWinName == fcp::kFcpMetaEntry;
        const std::string text(st.intWinBuf.empty() ? "" : st.intWinBuf.data());
        const bool okw = isMeta ? fcp::writeFcpMetadata(ctx.sourceImagePath, text)
                                : fcp::writeFcpHistory(ctx.sourceImagePath, text);
        if (okw) {
            st.intPanel.orig = text;
            if (isMeta) s_intMetaSize = text.size(); else s_intHistSize = text.size();
        }
        st.intWinName.clear();
        st.intDirty = false;
        fcp::flushFcpMetaWrites(250, ctx.sourceImagePath);
        g_viewer.showToast(okw ? _("内部条目已保存") : _("保存失败: 容器写入排队失败"), 2.5);
        return okw;
    }
    return false;
}

// (#15478风主令) rpc 驱动查找/替换(rpc meta.panel action=…): 打开的面板置 pending, 由
// EditorPanel 在编辑器渲染之后执行 — 与「上一个/下一个/替换/全部替换」按钮同路径。
static codeedit::PanelState* activeMetaPanel() {
    auto& st = s_fileMetaUi;
    if (st.textEditIdx >= 0) return &st.textPanel;
    if (!st.intWinName.empty()) return &st.intPanel;
    return nullptr;
}

bool editorMetaSetRepl(const std::string& repl) {
    codeedit::PanelState* ps = activeMetaPanel();
    if (!ps) return false;
    size_t n = repl.size() < 255 ? repl.size() : 255;
    memcpy(ps->repl, repl.c_str(), n); ps->repl[n] = 0;
    return true;
}

bool editorMetaRunAction(const std::string& action) {
    codeedit::PanelState* ps = activeMetaPanel();
    if (!ps) return false;
    int p = 0;
    if (action == "findNext") p = (int)codeedit::Pend::FindNext;
    else if (action == "findPrev") p = (int)codeedit::Pend::FindPrev;
    else if (action == "replaceOne") p = (int)codeedit::Pend::ReplaceOne;
    else if (action == "replaceAll") p = (int)codeedit::Pend::ReplaceAll;
    else if (action == "format") p = (int)codeedit::Pend::FormatJson;
    else return false;
    ps->pending = p;
    return true;
}

// (#15478风主令) 查找/替换快照(rpc meta.panel 断言用): 命中数/当前命中序号/选区字节/
// 光标行列。无打开面板 → matches=-1、其余为 0/-1。
void editorMetaFindState(int& matches, int& curMatch, int& selStart, int& selEnd,
                         int& caretLine, int& caretCol) {
    const codeedit::PanelState* ps = activeMetaPanel();
    matches = ps ? ps->matches : -1;
    curMatch = ps ? ps->curMatch : 0;
    selStart = ps ? ps->selStart : -1;
    selEnd = ps ? ps->selEnd : -1;
    caretLine = ps ? ps->caretLine : 0;
    caretCol = ps ? ps->caretCol : 0;
}

// (#15478风主令) 「文件→导入」: 选外部文件, 其内容载入编辑缓冲(不直接写回, 由「保存」提交)。
static void importTextFileIntoBuf(std::vector<char>& buf, codeedit::PanelState& st) {
#ifdef _WIN32
    std::string initDir = fileDialogInitialDir();
    wchar_t szFile[MAX_PATH] = L"";
    std::wstring initDirW;
    if (!initDir.empty()) {
        int wl = MultiByteToWideChar(CP_UTF8, 0, initDir.c_str(), -1, nullptr, 0);
        if (wl > 1) {
            initDirW.resize(wl - 1);
            MultiByteToWideChar(CP_UTF8, 0, initDir.c_str(), -1, initDirW.data(), wl);
        }
    }
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.lpstrFile = szFile;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrInitialDir = initDirW.empty() ? nullptr : initDirW.c_str();
    ofn.lpstrFilter = L"所有文件\0*.*\0";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return;                  // 用户取消
    int len = WideCharToMultiByte(CP_UTF8, 0, szFile, -1, nullptr, 0, nullptr, nullptr);
    std::string utf8Path(len > 0 ? len - 1 : 0, '\0');
    if (len > 1) WideCharToMultiByte(CP_UTF8, 0, szFile, -1, utf8Path.data(), len, nullptr, nullptr);
    std::ifstream f(fs::u8path(utf8Path), std::ios::binary);
    if (!f) { g_viewer.showToast(_("导入失败: 无法读取文件"), 3.0); return; }
    f.seekg(0, std::ios::end);
    size_t sz = (size_t)f.tellg();
    f.seekg(0);
    constexpr size_t kImportCap = 32u << 20;              // 导入上限 32MB
    if (sz > kImportCap) sz = kImportCap;
    std::vector<char> bytes(sz ? sz : 1);
    if (sz) f.read(bytes.data(), (std::streamsize)sz);
    if (!(f.good() || f.eof())) { g_viewer.showToast(_("导入失败: 读取中断"), 3.0); return; }
    fillEditBuf(buf, bytes.data(), sz);
    st.boundName.clear();                                 // 面板按新内容复位基准
    std::string fn = utf8Path;
    auto slash = fn.find_last_of("\\/");
    if (slash != std::string::npos) fn = fn.substr(slash + 1);
    g_viewer.showToast(std::string(_("已导入")) + ": " + fn, 3.0);
#else
    (void)buf; (void)st;
#endif
}

// ============================================================================
// (#15445 风主令) 元数据文本条目弹出编辑面板 — codeedit::EditorPanel(工具条/
// 查找替换/语法高亮/状态栏)。renderMetadataItemsList 内调用(处于该列表 PushID
// 作用域, 文件级/帧级面板互不串ID)。编辑即写回 item.data + metadataDirty。
// ============================================================================
static void renderMetaTextEditWindow(EditorContext& ctx,
                                     std::vector<fcp::FcpMetadataItem>& items,
                                     MetaListUiState& ui) {
    if (ui.textEditIdx < 0 || ui.textEditIdx >= (int)items.size()) { ui.textEditIdx = -1; return; }
    auto& item = items[ui.textEditIdx];
    if (!item.isText() && editorMetaCategoryOf(item.name, item.type) != 1) {
        ui.textEditIdx = -1; return;   // 音频/二进制条目(或被删)→关面板
    }

    // (#15478风主令) 显式保存语义: 缓冲仅在开窗或条目被外部改动(lua meta.set/撤销
    // 重做/文件导入)时装载; 编辑中的内容不被覆盖, 点「保存」才写回条目。
    const std::string cur(item.data.begin(), item.data.end());
    if (ui.winNeedFill || ui.winSynced != cur) {
        fillEditBuf(ui.winBuf, item.data.data(), item.data.size());
        ui.winSynced = cur;
        ui.textPanel.boundName.clear();   // 面板按新内容复位(基准 orig/焦点/查找态)
        ui.winNeedFill = false;
    }

    codeedit::PanelCallbacks cb;
    cb.onExport = [&item]() { exportMetadataItemToFile(item); };
    cb.onImport = [&]() { importTextFileIntoBuf(ui.winBuf, ui.textPanel); };
    cb.onSave = [&]() {
        const std::string nb(ui.winBuf.empty() ? "" : ui.winBuf.data());
        item.data.assign(nb.begin(), nb.end());
        ui.winSynced = nb;
        ctx.metadataDirty = true;
        g_viewer.showToast(_("元数据条目已保存"), 2.0);
    };
    const char* hint = item.isStartupScript()
        ? _("此条目为内嵌启动脚本，打开文档时自动执行（可在设置中禁用）。") : nullptr;

    ui.textPanel.edited = false;
    const bool keep = codeedit::EditorPanel(ui.ownerLayer ? "frameEd" : "fileEd",
                                            ui.textPanel, item.name, /*readOnly=*/false,
                                            ui.winBuf, cb, hint);
    if (!keep) { ui.textEditIdx = -1; ui.winSynced.clear(); }   // 「取消」/X = 放弃改动
}

// ============================================================================
// 元数据列表通用渲染 — 文件级面板(renderInlinePanels)与
// 帧级面板(renderToolPanel动画设置内"元数据项目")共用
// 布局: [添加文本][导入文件]按钮行 / <折叠箭头>文本(N) / <折叠箭头>文件(N)
// ============================================================================
static void renderMetadataItemsList(EditorContext& ctx, std::vector<fcp::FcpMetadataItem>& items,
                                    MetaListUiState& ui, Layer* ownerLayer) {
    // 帧级: 切换目标图层时重置(同名下标错位防脏写文本)
    if (ui.ownerLayer != ownerLayer) {
        ui.ownerLayer = ownerLayer;
        ui.textEditIdx = -1;   // (#15387) 独立编辑窗随图层切换关闭
    }
    ImGui::PushID(ownerLayer ? "frameMeta" : "fileMeta"); // 面板内控件ID隔离

    // 添加行 = [添加文本] [导入文件] 两按钮(无类型下拉/名称输入)
    // 添加文本: 自动名"文本N", 名称自动复制到文本内容
    // 导入文件: 扩展名自动识别音频(audio)/其他(binary), 名称=文件名
    ImGui::BeginDisabled(editorReadOnlyActive());   // (#3038) 只读模式: 元数据条目不可增删改
    {
        // (#3070 F7) 统一按钮行(等宽+自动预留n个间距+i18n, 替代裸 avail+SameLine(0,4))
        const char* const addLabels[]{"添加文本","导入文件"};
        switch(uisl::buttonRow(addLabels,2)){
            case 0: {
                fcp::FcpMetadataItem it;
                char autoName[64];
                // (#2924风主令) 自动名"文本NN"两位补零(与图层"图层01"命名同风格, 列表排序友好)
                snprintf(autoName, sizeof(autoName), "%s%02d", _("文本"), ui.nextAutoName++);
                it.name = autoName;
                it.type = "text";
                // 名称自动复制到文本内容(随后可直接编辑)
                it.data.assign(it.name.begin(), it.name.end());
                items.push_back(std::move(it));
                ui.textOpen = true;   // 展开文本类别
                ctx.metadataDirty = true;
                break;
            }
            case 1:
                // ownerLayer非空→导入到帧级; 完成时drain展开文件类别
                browseAndImportMetadataFile(ctx, "", ownerLayer);
                break;
            default: break;
        }
    }
    ImGui::EndDisabled();
    ImGui::Spacing();

    // (#15524/#15525风主令) .fcc 内部条目(.fcc.json/.fcc.history.json)是一种**文本文件**,
    // 归入「文本文件」类别(统一行 UI, 名称只读); 内容字节数按工程文件 mtime 刷新
    // (面板持焦/有未落定改动时另有防覆盖逻辑)。
    const bool hasInternal = !ownerLayer && fcp::isFccPath(ctx.sourceImagePath);
    long long mtimeNow = 0;
    if (hasInternal) {
        std::error_code ec;
        auto t = std::filesystem::last_write_time(
            fcc::utf8ToPath(ctx.sourceImagePath), ec);
        if (!ec) mtimeNow = (long long)t.time_since_epoch().count();
        if (ctx.sourceImagePath != s_intPath || mtimeNow != s_intMtime) {
            s_intPath = ctx.sourceImagePath;
            s_intMtime = mtimeNow;
            s_intMetaSize = intEntryText(ctx.sourceImagePath, fcp::kFcpMetaEntry).size();
            s_intHistSize = intEntryText(ctx.sourceImagePath, fcp::kFcpHistoryEntry).size();
        }
    }

    // 布局: 每个条目一行 = [名称输入框] + [编辑](文本/文本文件) + [导出] + [删除];
    // 行内一律不放内容编辑框 —— 内容只在弹出的文本编辑面板里改(#15445风主令)。
    int nText = 0, nTextFile = 0, nFile = 0;
    for (auto& it : items) {
        const int cat = editorMetaCategoryOf(it.name, it.type);
        if (cat == 0) nText++; else if (cat == 1) nTextFile++; else nFile++;
    }
    if (hasInternal) nTextFile += 2;   // .fcc.json + .fcc.history.json

    // ── 文本分类头(纯文本条目: type=text 且名称无文本扩展名, 如"文本01") ──
    {
        ImGuiTreeNodeFlags tf = ui.textOpen ? ImGuiTreeNodeFlags_DefaultOpen : 0;
        char head[64];
        snprintf(head, sizeof(head), "%s (%d)", _("文本"), nText);
        ui.textOpen = ImGui::CollapsingHeader(head, tf);
    }
    if (ui.textOpen) {
        ImGui::Indent(6.f);
        ImGui::BeginDisabled(editorReadOnlyActive());   // (#3038) 只读: 条目名/内容不可改
        bool anyText = false;
        for(size_t mi = 0; mi < items.size(); mi++){
            if(editorMetaCategoryOf(items[mi].name, items[mi].type) != 0) continue;
            anyText = true;
            if(!renderMetaItem(ctx, items, ui, mi)) break;
        }
        ImGui::EndDisabled();
        if(!anyText) ImGui::TextDisabled("%s",_("无文本条目"));
        ImGui::Unindent(6.f);
    }

    // ── 文本文件分类头(#15445/#15524风主令: json/lua 等文本文件行内不放编辑框,
    //     「编辑」弹出专业文本编辑面板=语法高亮/行号/查找替换; 「导出」导出为外部文件) ──
    {
        ImGuiTreeNodeFlags tf = ui.textFileOpen ? ImGuiTreeNodeFlags_DefaultOpen : 0;
        char head[80];
        snprintf(head, sizeof(head), "%s (%d)", _("文本文件"), nTextFile);
        ui.textFileOpen = ImGui::CollapsingHeader(head, tf);
    }
    if (ui.textFileOpen) {
        ImGui::Indent(6.f);
        ImGui::BeginDisabled(editorReadOnlyActive());   // (#3038) 只读: 条目名/删除不可用
        bool anyTf = hasInternal;                       // .fcc 工程恒有两个内部文本文件
        for(size_t mi = 0; mi < items.size(); mi++){
            if(editorMetaCategoryOf(items[mi].name, items[mi].type) != 1) continue;
            anyTf = true;
            if(!renderMetaItem(ctx, items, ui, mi)) break;
        }
        // 内部文本文件条目: 与用户条目同一行形式, 唯一区别是名称输入框只读
        if (hasInternal) {
            renderInternalMetaRow(ctx, ui, fcp::kFcpMetaEntry, s_intMetaSize, mtimeNow);
            renderInternalMetaRow(ctx, ui, fcp::kFcpHistoryEntry, s_intHistSize, mtimeNow);
        }
        ImGui::EndDisabled();
        if(!anyTf) ImGui::TextDisabled("%s",_("无文本文件条目"));
        ImGui::Unindent(6.f);
    }

    // ── 文件分类头(音频与其它二进制文件条目) ──
    {
        ImGuiTreeNodeFlags tf = ui.fileOpen ? ImGuiTreeNodeFlags_DefaultOpen : 0;
        char head[64];
        snprintf(head, sizeof(head), "%s (%d)", _("文件"), nFile);
        ui.fileOpen = ImGui::CollapsingHeader(head, tf);
    }
    if (ui.fileOpen) {
        ImGui::Indent(6.f);
        ImGui::BeginDisabled(editorReadOnlyActive());   // (#3038) 只读: 条目名/删除不可用
        bool anyFile = false;
        for(size_t mi = 0; mi < items.size(); mi++){
            if(editorMetaCategoryOf(items[mi].name, items[mi].type) != 2) continue;
            anyFile = true;
            if(!renderMetaItem(ctx, items, ui, mi)) break;
        }
        ImGui::EndDisabled();
        if(!anyFile) ImGui::TextDisabled("%s",_("无文件条目"));
        ImGui::Unindent(6.f);
    }

    // (#15387 风主令) 文本条目独立编辑窗口(语法高亮+行号+语法错误提示),
    // 每列表一个; 处于本列表 PushID 作用域 → 文件级/帧级窗 ID 隔离。
    renderMetaTextEditWindow(ctx, items, ui);

    // (#15524风主令) 内部条目是「文本文件」(容器内 json 文件), 行 UI 在「文本文件」类别内;
    // 编辑面板仍独立浮动且不随类别折叠消失, 改动即时写回容器。
    if (hasInternal) renderInternalMetaPanel(ctx, ui, mtimeNow);
    ImGui::PopID();
}




// ============================================================================
// 坐标转换: 屏幕→画布 (基于g_viewer图片变换)
// (#2957) 转发 EditorContext::screenToCanvas — 含画布旋转/翻转逆变换
// (与渲染MVP同一数学), 画笔/选区/套索等全部画布交互命中恒与显示一致。
// 无旋转时与旧式(baseW*scale左上锚定换算)逐位一致(同构数学)。
// ============================================================================
static void screenToCanvas(float sx,float sy,float&cx,float&cy){
    auto&ctx=editorCtx();auto&v=g_viewer;
    if(!v.dimsLoaded||ctx.canvasW<=0){cx=sx;cy=sy;return;}
    ctx.screenToCanvas(sx,sy,cx,cy);
}

static bool isMouseOnImage(float sx,float sy){
    auto&v=g_viewer;
    if(!v.dimsLoaded)return false;
    float imgL,imgT,imgR,imgB;getImageRect(imgL,imgT,imgR,imgB);
    return sx>=imgL&&sx<=imgR&&sy>=imgT&&sy<=imgB;
}

// 面板宽度锁定回调数据
struct PanelLockW{float pw;float sh;};
static void panelLockWidthCb(ImGuiSizeCallbackData*data){
    auto*d=(PanelLockW*)data->UserData;
    data->DesiredSize.x=d->pw;
    if(data->DesiredSize.y<50)data->DesiredSize.y=50;
    if(data->DesiredSize.y>d->sh)data->DesiredSize.y=d->sh;
}

// (#15137) 用户文档路径 — 插件编辑源工程(PDF等, 工程 metadata 含 fcc_edit_source)的
// ctx.sourceImagePath 只是转换产出的缓存 .fcc(如 D:\...\t\.fcc_cache\test.fcc), 保存经
// 插件写回**原源文件**(v47/#2938) → UI 一切面向用户的路径(显示/默认目录/默认文件名)
// 必须用 pdfEditSource; 保存动作的目标路径仍用 sourceImagePath(写回由该工程触发)。
static const std::string& editorDocPath(){
    auto& ctx = editorCtx();
    return !ctx.pdfEditSource.empty() ? ctx.pdfEditSource : ctx.sourceImagePath;
}

// 另存对话框首选文件类型(需求#15149): ①(#15353)用户打开的 .fcc 工程文件(非
// 插件 .fcc_cache 会话缓存) → 默认 FCC(工程即用户工作对象, 写回插件源格式需
// 在对话框显式另选); ②纯插件源编辑会话(PDF 转换产出的 .fcc_cache 工程) →
// 以编辑源格式(PDF 等)为默认 — 保存即写回原源文档。原生格式仍默认 FCC
// (保持既有"多层无损"语义不变)。
static std::string editorSavePreferredExt(){
    auto& ctx = editorCtx();
    // ①工程文件本身在用户路径(非插件缓存目录) → 工程即保存对象
    const std::string& proj = ctx.sourceImagePath;
    if (proj.size() >= 5 &&
        _stricmp(proj.c_str() + proj.size() - 4, ".fcc") == 0 &&
        proj.find("/.fcc_cache/") == std::string::npos &&
        proj.find("\\.fcc_cache\\") == std::string::npos)
        return "fcc";
    const std::string& doc = editorDocPath();
    auto dot = doc.find_last_of('.');
    auto slash = doc.find_last_of("/\\");
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return "";
    std::string e = doc.substr(dot + 1);
    std::transform(e.begin(), e.end(), e.begin(), ::tolower);
    return PluginHost::instance().isEditProviderExt(e) ? e : std::string();
}

// 另存为逻辑: 有路径直接保存, 无路径先浏览
#ifdef _WIN32
// 另存对话框默认目录=原文件目录(无原文件则不指定, 系统默认)
// 无编辑对象(新建画布)时回退当前查看图片目录
// 返回UTF-8路径(editorSaveDialog内部自行转宽字符)
static std::string editorSaveInitialDirUtf8(){
    const std::string& doc = editorDocPath();
    if (!doc.empty()) {
        auto slashPos = doc.find_last_of("/\\");
        std::string dir = (slashPos != std::string::npos) ? doc.substr(0, slashPos) : "";
        return dir;
    }
    // 新建画布无编辑对象: 回退当前查看图片目录
    return fileDialogInitialDir();
}
static void handleSaveAs(){
    if(!s_saveAsPath.empty()){
        // 有路径: 异步保存
        editorSaveToPathAsync(s_saveAsPath);
    } else {
        // 无路径: 先浏览
        // Vista+ IFileSaveDialog — 默认文件名不带扩展名, 输入扩展名自动切类型
        std::string baseName;
        const std::string& doc = editorDocPath();   // (#15137) 默认名取自原源文件(PDF), 非缓存.fcc
        if(!doc.empty()){
            auto slashPos = doc.find_last_of("/\\");
            baseName = (slashPos!=std::string::npos)?doc.substr(slashPos+1):doc;
            auto dotPos = baseName.find_last_of('.');
            if(dotPos!=std::string::npos) baseName = baseName.substr(0,dotPos);
        }
        if(baseName.empty()) baseName = "image";
        std::string outPath;
        int filterIndex = 0;
        auto r = editorSaveDialog(baseName, editorSaveInitialDirUtf8(), outPath,
                                  filterIndex, editorSavePreferredExt());
        if (r == SaveDialogResult::UnsupportedExt) {
            // (#2893) 路径动态 → 稳定身份键
            g_viewer.showToast(_("不支持的扩展名: ") + outPath,
                               g_config.toastDuration, kToastColDefault,
                               "不支持的扩展名");
            return;
        }
        if (r != SaveDialogResult::Ok) return;
        s_saveAsPath = outPath;
        // WebP模式由类型决定: 4=动画(图层为帧) 5=合并
        if(filterIndex == 4) editorSetWebpSaveMode(1);
        else if(filterIndex == 5) editorSetWebpSaveMode(2);
        else editorSetWebpSaveMode(0);
        editorSaveToPathAsync(s_saveAsPath);
    }
}

// 浏览另存为路径
static void browseSaveAsPath(){
    std::string baseName;
    const std::string& doc = editorDocPath();   // (#15137) 默认名/目录取自原源文件(PDF)
    if(!doc.empty()){
        auto slashPos = doc.find_last_of("/\\");
        baseName = (slashPos!=std::string::npos)?doc.substr(slashPos+1):doc;
        auto dotPos = baseName.find_last_of('.');
        if(dotPos!=std::string::npos) baseName = baseName.substr(0,dotPos);
    }
    if(baseName.empty()) baseName = "image";
    // Vista+ IFileSaveDialog — 默认文件名不带扩展名, 输入扩展名自动切类型
    std::string outPath;
    int filterIndex = 0;
    auto r = editorSaveDialog(baseName, editorSaveInitialDirUtf8(), outPath,
                              filterIndex, editorSavePreferredExt());
    if (r == SaveDialogResult::UnsupportedExt) {
        // (#2893) 路径动态 → 稳定身份键
        g_viewer.showToast(_("不支持的扩展名: ") + outPath,
                           g_config.toastDuration, kToastColDefault,
                           "不支持的扩展名");
        return;
    }
    if (r != SaveDialogResult::Ok) return;
    s_saveAsPath = outPath;
    // WebP模式由类型决定: 4=动画(图层为帧) 5=合并
    if(filterIndex == 4) editorSetWebpSaveMode(1);
    else if(filterIndex == 5) editorSetWebpSaveMode(2);
    else editorSetWebpSaveMode(0); // 其它格式重置为自动
}
#else
static void handleSaveAs(){ editorSave(true); }
static void browseSaveAsPath(){}
#endif

// 统一保存入口: 右键菜单"保存"/快捷键/面板按钮 全部经此
// - path非空: 填入工具面板保存路径输入框并异步保存(带进度动画)
// - path为空: 走工具面板保存按钮逻辑(有路径直接存, 无路径先浏览)
void editorUnifiedSave(const std::string& path){
    auto& ctx = editorCtx();
    // 源格式不支持编码(如tiff/psd) → 实际保存路径≠原路径:
    // 面板路径框应填实际保存路径(原路径改.fcc扩展), 而不是原文件路径
    auto resolveActualSavePath = [](const std::string& p, EditorContext& c) -> std::string {
        if (p.empty() || c.sourceImagePath.empty()) return p;
        std::string srcExt;
        auto sd = c.sourceImagePath.find_last_of('.');
        if (sd != std::string::npos) {
            srcExt = c.sourceImagePath.substr(sd + 1);
            std::transform(srcExt.begin(), srcExt.end(), srcExt.begin(), ::tolower);
        }
        static const char* const kEnc[] = {
            "fcc", "ora", "avif", "webp", "webm", "mp4", "png", "jpg", "jpeg", "bmp", "tga", "ico", "ani", "svg", "gif"
        };
        bool enc = false;
        for (const char* e : kEnc) if (srcExt == e) { enc = true; break; }
        if (enc) return p;
        // 不可编码: 目标扩展改.fcc(editorSaveToPath/editorSave兜底同款语义)
        auto dot = p.find_last_of('.');
        // 仅当p就是源路径(用户"保存"语义)才改扩展; 显式指定的其他路径(已带扩展)不动
        if (dot != std::string::npos && p == c.sourceImagePath)
            return p.substr(0, dot) + ".fcc";
        return p;
    };
    if(!path.empty()){
        s_saveAsPath = resolveActualSavePath(path, ctx); // 自动填写工具面板的保存路径输入框(实际保存路径)
        editorSetWebpSaveMode(0);     // 路径决定格式, 无法预知webp意图→自动
        editorSaveToPathAsync(s_saveAsPath);
    } else {
        handleSaveAs();               // 工具面板保存按钮同款逻辑(含浏览)
    }
}

// ============================================================================
// (#2862) 半透明色块透出底色标准棋盘格 — 与图片显示区(全透明时)棋盘格同款:
// 同ps.hlsl GPU checker口径((x+y)%2交替, 102/153灰), 8px方格逐格绘制
// (无纹理采样拉伸, 小尺寸区域不产生斜纹摩尔纹)
// ============================================================================
static void drawColorCheckerUnder(ImDrawList* dl, const ImVec2& mn, const ImVec2& mx){
    const int cell = 8;
    const ImU32 colA = IM_COL32(102,102,102,255);   // (x+y)偶
    const ImU32 colB = IM_COL32(153,153,153,255);   // (x+y)奇
    const int x0=(int)mn.x, y0=(int)mn.y;
    const int x1=(int)mx.x, y1=(int)mx.y;
    for(int y=y0;y<y1;y+=cell){
        for(int x=x0;x<x1;x+=cell){
            float ex=std::min((float)(x+cell),mx.x), ey=std::min((float)(y+cell),mx.y);
            if(ex<=(float)x||ey<=(float)y)continue;
            dl->AddRectFilled(ImVec2((float)x,(float)y),ImVec2(ex,ey),
                              ((((x-x0)/cell)+((y-y0)/cell)&1))?colB:colA);
        }
    }
}

// (#3021) 画笔预览类底色(笔迹预览/预设画笔图标/历史画笔图标):
// 画布内容面积占比最大颜色(主色, editor.cpp异步提取链, 每次编辑操作后更新);
// 主色半透明(alpha<250含全透明)→先铺标准棋盘格为底再alpha混合主色; 主色近不
// 透明→纯色; 无有效主色(提取中/失败)→纯棋盘格(旧行为)。
// (250阈值: ≥250的不透明度视觉不可分辨, 纯色可避免棋盘纹理噪感)
static void drawDomColorBgUnder(ImDrawList* dl, const ImVec2& mn, const ImVec2& mx){
    uint8_t c[4];
    if(!editorDominantColor(c)){                 // 提取中/失败 → 棋盘格
        drawColorCheckerUnder(dl,mn,mx);
        return;
    }
    if(c[3]<250)drawColorCheckerUnder(dl,mn,mx); // 半透明主色 → 棋盘格为底
    dl->AddRectFilled(mn,mx,IM_COL32(c[0],c[1],c[2],c[3]));
}

// (#2957) 画布旋转/翻转 → 面板缩略图(图层行/页面行)内容跟随显示链:
// 主画面显示= R(canvasRot)·F(flip), 缩略图同一链 — quad归一化点(x,y)
// → 内容uv为其逆变换 F·R⁻¹(与主画面逐位同口径, 数据本身不旋转)。
static ImVec2 edOrientThumbUv(float x, float y, const EditorContext& ctx){
    float u=x, v=y;
    switch(((ctx.canvasRot%360)+360)%360){
        case 90:  u=y;     v=1.f-x; break;   // R⁻¹(90CW)=R270
        case 180: u=1.f-x; v=1.f-y; break;
        case 270: u=1.f-y; v=x;     break;
        default: break;                       // 0°: 恒等
    }
    if(ctx.canvasFlipH) u=1.f-u;
    if(ctx.canvasFlipV) v=1.f-v;
    return ImVec2(u,v);
}
// orient感知缩略图: 默认orient退化为普通AddImage; 非默认四角uv重映射
static void edDrawThumbOrient(ImDrawList* dl, ImTextureID tid,
                               const ImVec2& tl, const ImVec2& br,
                               const EditorContext& ctx,
                               float imgW = 0.f, float imgH = 0.f){
    if(!tid) return;
    // (#2974/风主令) 缩略图保原图纵横比(letterbox居中): 方形槽内适配,
    // imgW/imgH=纹理源尺寸(0=不修正=旧行为)
    ImVec2 c0 = tl, c1 = br;
    if(imgW > 0.f && imgH > 0.f){
        const float slotW = br.x - tl.x, slotH = br.y - tl.y;
        if(slotW > 1.f && slotH > 1.f){
            const float s = std::min(slotW / imgW, slotH / imgH);
            const float dw = imgW * s, dh = imgH * s;
            c0 = {tl.x + (slotW - dw) * 0.5f, tl.y + (slotH - dh) * 0.5f};
            c1 = {c0.x + dw, c0.y + dh};
        }
    }
    if(ctx.canvasOrientIsDefault()){
        dl->AddImage(tid, c0, c1, ImVec2(0,0), ImVec2(1,1));
        return;
    }
    dl->AddImageQuad(tid, c0, ImVec2(c1.x,c0.y), c1, ImVec2(c0.x,c1.y),
                     edOrientThumbUv(0,0,ctx), edOrientThumbUv(1,0,ctx),
                     edOrientThumbUv(1,1,ctx), edOrientThumbUv(0,1,ctx));
}

// ============================================================================
// 左面板: 编辑工具+属性 (吸附图片左/右边缘, isLeftSide记忆默认侧)
// ============================================================================
// ============================================================================
// (#3042 S3) SVG SMIL/CSS 动画时间轴编辑 — 工具面板尾节(活动层=SVG来源矢量层
// 时显示): 播放控制(编辑独立时钟 svgAnimTime) + 轨道列表(选择/删除/新增) +
// 选中轨道全字段编辑(目标/属性/时序/叠加/插值模式) + 关键帧 t/值 增删
// (颜色=ColorEdit4, 数字=InputFloat, transform=参数表)。
// 编辑置 tr.edited → 导出按 synthSmilElement 重生成 SMIL; 显示链
// (ensureSvgAnimVectorDisplay) 每帧按 ctx.svgAnimTime 实时求值=编辑即预览。
// ============================================================================
static bool svgAnimAttrIsColor(const std::string& a) {
    return a == "fill" || a == "stroke";
}
static bool svgAnimAttrIsXform(const std::string& a) {
    return a == "translate" || a == "scale" || a == "rotate" ||
           a == "skewX" || a == "skewY";
}
// 关键帧值编辑(按属性类型分派): 返回 true=值被修改
static bool svgAnimEditKeyValue(svganim::Track& tr, svganim::Key& k, const char* id) {
    bool changed = false;
    if (svgAnimAttrIsColor(tr.attribute)) {
        uint8_t c[4] = {0, 0, 0, 255};
        svganim::parseColor(k.value, c);
        ImVec4 col(c[0] / 255.f, c[1] / 255.f, c[2] / 255.f, c[3] / 255.f);
        if (ImGui::ColorEdit4(id, (float*)&col,
                              ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_AlphaBar)) {
            char v[16];
            snprintf(v, sizeof v, "#%02X%02X%02X%02X",
                     (int)(col.x * 255 + 0.5f), (int)(col.y * 255 + 0.5f),
                     (int)(col.z * 255 + 0.5f), (int)(col.w * 255 + 0.5f));
            k.value = v;
            changed = true;
        }
    } else if (svgAnimAttrIsXform(tr.attribute)) {
        std::vector<float> ns;
        svganim::parseNums(k.value, ns);
        ns.resize(std::max<size_t>(ns.size(), 2), 0.f);
        float a = ns[0], b = ns[1];
        ImGui::PushID(id);
        ImGui::SetNextItemWidth(uiPx(70));
        if (ImGui::InputFloat("##a", &a, 0, 0, "%.4g")) changed = true;
        if (tr.attribute == "translate" || tr.attribute == "scale") {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(uiPx(70));
            if (ImGui::InputFloat("##b", &b, 0, 0, "%.4g")) changed = true;
        }
        ImGui::PopID();
        if (changed) {
            char v[64];
            if (tr.attribute == "translate" || tr.attribute == "scale")
                snprintf(v, sizeof v, "%.4g,%.4g", a, b);
            else
                snprintf(v, sizeof v, "%.4g", a);
            k.value = v;
        }
    } else {
        float f = (float)atof(k.value.c_str());
        ImGui::SetNextItemWidth(uiPx(70));
        if (ImGui::InputFloat(id, &f, 0, 0, "%.4g")) {
            char v[48];
            snprintf(v, sizeof v, "%.4g", f);
            k.value = v;
            changed = true;
        }
    }
    return changed;
}

static AnimSetPanelDbg s_animSetDbg;   // (#3053 S2) 动画设置面板快照(每帧重填)
AnimSetPanelDbg getAnimSetPanelDbg(){ return s_animSetDbg; }

// (#3067 F5) 帧插值枚举<->UI序: UI下拉{离散,线性,样条,等速,淡入} ↔ 存储值
// 0=离散(原none旧值兼容) 1=线性 2=淡入(fcc扩展) 3=样条 4=等速(与editor.h同步)
static const int kFrameInterpUiVal[5] = { 0, 1, 3, 4, 2 };
static int frameInterpUiIdx(int v) {
    for (int i = 0; i < 5; ++i)
        if (kFrameInterpUiVal[i] == v) return i;
    return 0;   // 未知值→离散位兜底
}

// (#3053 S2) 动画设置面板·矢量图参数编辑器 — 单选动画素材层(isAnimationFrame
// 且矢量/曲线层)时参考SVG动画面板参数集编辑该层选中曲线的 curveStyles[ci]:
// 填充(渐变/纯色)与描边参数。修改→svgBypassDirty(SVG原文失效,导出重生成)+
// markDirty+needsUpdate; 释放鼠标一次undo快照(同调光调色面板#2734-11范式);
// 不动锚点=与画布锚点编辑共存。
static void renderAnimVecParams(EditorContext& ctx, Layer& l) {
    static bool s_vecUITouched = false;   // 本轮编辑会话有修改(释放鼠标入历史)
    const int n = (int)l.curveStyles.size();   // 与curveAnchors一一对应(alignCurveMeta)
    static int s_curve = 0;
    if (s_curve >= n) s_curve = n - 1;
    if (s_curve < 0) s_curve = 0;
    if (n <= 0) return;
    Layer::VectorStyle& st = l.curveStyles[s_curve];
    bool ch = false;
    // 曲线选择(层内curveAnchors序, 写法同SVG动画面板目标下拉)
    {
        char buf[48] = "";
        snprintf(buf, sizeof buf, "%s %d", _("曲线"), s_curve + 1);
        if (ImGui::BeginCombo(_("曲线"), buf)) {
            for (int c = 0; c < n; c++) {
                char cb[64];
                snprintf(cb, sizeof cb, "%s %d", _("曲线"), c + 1);
                ImGui::PushID(c);
                if (ImGui::Selectable(cb, s_curve == c)) s_curve = c;
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
    }
    // ── 填充(闭合曲线): 启用/起始色/不透明度/止色(双端同色=纯填充隐藏止色) ──
    {
        bool gf = st.gradFill;
        if (ImGui::Checkbox(_("填充"), &gf)) { st.gradFill = gf; ch = true; }
        if (ImGui::IsItemHovered())
            uiTip("%s", _("闭合曲线的填充(渐变起始色→止色, 同色=纯色)"));
        if (st.gradFill) {
            // (#3077 F10-问题2) 纯色(gc1==gc2)改填充色/不透明度: 双端同步保持
            // 纯色。此前只改 gc1 → 纯色悄悄变渐变(gc2 留旧色), S4 导出 anyGrad
            // 判定走 fill-g1/g2 双轨(values=新色/旧色), 重载物化=新→旧渐变 ≠
            // 用户改的纯色 = 帧图层改色保存丢失(风主#15482)。
            const bool solid = (memcmp(st.gc1, st.gc2, 4) == 0);
            if (uiColorRow("##animVecGc1", _("填充色"), st.gc1)) {
                if (solid) memcpy(st.gc2, st.gc1, 4);
                ch = true;
            }
            float fa = st.gc1[3] / 255.f;
            if (sliderRow("##animVecGc1A", &fa, 0.f, 1.f, _("填充不透明度"))) {
                st.gc1[3] = (uint8_t)(fa * 255.f + 0.5f);
                if (solid) st.gc2[3] = st.gc1[3];
                ch = true;
            }
            if (memcmp(st.gc1, st.gc2, 4) != 0 &&   // 双端不同色→渐变止色
                uiColorRow("##animVecGc2", _("渐变止色"), st.gc2)) ch = true;
        }
    }
    // ── 描边(边线): 启用判定=线宽>0.01 /色/线宽/不透明度 ──
    {
        bool se = st.size > 0.01f;
        if (ImGui::Checkbox(_("描边"), &se)) {
            st.size = se ? (st.size > 0.01f ? st.size : 2.f) : 0.f;
            ch = true;
        }
        if (ImGui::IsItemHovered())
            uiTip("%s", _("沿曲线的边线(取消=无线宽, 结构字段保留)"));
        if (st.size > 0.01f) {
            if (uiColorRow("##animVecCol", _("描边色"), st.color)) ch = true;
            float v = st.size;
            if (sliderRow("##animVecSize", &v, 0.f, 100.f, _("线宽"))) {
                st.size = v; ch = true;
            }
            float op = st.opacity;
            if (sliderRow("##animVecOp", &op, 0.f, 1.f, _("描边不透明度"))) {
                st.opacity = op; ch = true;
            }
        }
    }
    if (ch) {
        l.svgBypassDirty(s_curve);   // SVG原文失效(修改后导出重生成)
        ctx.markDirty();
        g_viewer.needsUpdate = true;
        s_vecUITouched = true;
    }
    // 编辑会话结束(释放鼠标)→一次undo快照(滑条/勾选/颜色连续修改统一口径)
    if (s_vecUITouched && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
        s_vecUITouched = false;
        pushHistorySnapshot();
    }
}

// (#3070 F7) 工具面板宽度自动化快照(结构见 editor_ui.h): 每帧重填, RPC
// editor.info.toolPanel 暴露 → 自动化断言"连续N帧宽度不单调增长"(违例 FAIL)。
static ToolPanelDbg s_toolPanelDbg;
ToolPanelDbg getToolPanelDbg(){ return s_toolPanelDbg; }
// 用户拖宽记忆(#15094-2 图层面板同惯例: 会话期保持, 不落盘)
static bool  s_leftUserSized=false;
static float s_leftUserW=0.f;
// 高度控制器状态: 上一帧给出的面板高(死区比较基准, 见 renderLeftPanel ph 计算)
static float s_leftPanelH=0.f;


// (#3320 refine3项19) renderLeftPanel按面板UI域拆分 — 纯搬运, 行为零变更

// 调色板+当前颜色域: 预定义色板网格/前景背景重叠色块/交换/弹出选择器
static void renderLeftPaletteBlock(EditorContext& ctx){
    // (#2996风主令) 预定义色板: 每行10个×3行=30色(HSV全部重新定义), 间隙紧密排列(原2px
    // 口径); 网格铺满色板区 ⇒ 选色区域高度较原版-31%且色板右缘↔前景色块间隔维持不变
    static std::vector<uint8_t> s_palette;
    if(s_palette.empty()) buildEditorPalette(s_palette);
    int cols=kPalCols;
    int rows=kPalRows;
    int nSwatch=(int)s_palette.size()/4;   // 色数=字节数/4 (30)

    float availW=ImGui::GetContentRegionAvail().x;
    const float swGap=uiPx(2.f);           // 色块间隙(紧密, 原口径)
    const float csCap=uiPx(26.f);          // 边长上限(超宽面板保底)
    float fgLeftShift=uiPx(13.3f);         // 前景块相对背景块基准左移(原20px×2/3口径)
    const float palGap=uiPx(6.f);          // (#15222追加) 色板网格右缘↔前景块左缘间隔=原3px+3px
    float csActual=csCap, paletteH=rows*csCap+(rows-1)*swGap;
    float cbSz=0.f, overlap=0.f, cbX=0.f, gridW=0.f;
    // 求解: 网格铺满色板区+方块组右对齐+与色板间隔palGap; r=方块边长/色板高度。
    // (#15222追加) r=0.604 ⇒ 前景块顶边与3行色板顶、背景块底边与色板底上下精确对齐
    // (组总高=cbSz+垂直错位=palH), 同时保持上午形态错位比例(水平0.603/垂直0.655边长,
    // 小幅重叠1/4); 左移量=水平错位-重叠=0.352边长, 随边长收敛
    auto solve=[&](float r){
        csActual=csCap; paletteH=rows*csCap+(rows-1)*swGap;
        for(int iter=0;iter<8;iter++){
            cbSz=paletteH*r;
            overlap=cbSz*0.25f;
            cbX=availW-cbSz-overlap;                 // 背景块右缘右对齐容器(-3px)
            gridW=(cbX-fgLeftShift)-palGap;
            csActual=(std::max)(uiPx(6.f),(std::min)(csCap,(gridW-(cols-1)*swGap)/(float)cols));
            paletteH=rows*csActual+(rows-1)*swGap;
        }
        return cbSz;
    };
    for(int outer=0;outer<4;outer++){
        fgLeftShift=(std::max)(uiPx(2.f),solve(0.604f)*0.352f);
    }
    solve(0.604f);

    ImDrawList*dl=ImGui::GetWindowDrawList();
    ImVec2 gridStart=ImGui::GetCursorScreenPos();

    // 调色板绘制 (#15222: 布局求解值为非整像素, 逐块取整对齐像素——半像素边缘会被
    // ImGui抗锯齿糊化, 原版边长恰为整数22故清晰; 此处保持网格整体位置不变)
    for(int i=0;i<nSwatch;i++){
        int col=i%cols,row=i/cols;
        float x=gridStart.x+col*(csActual+swGap),y=gridStart.y+row*(csActual+swGap);
        ImVec2 mn{(float)std::floorf(x+0.5f),(float)std::floorf(y+0.5f)};
        ImVec2 mx{(float)std::floorf(x+csActual+0.5f),(float)std::floorf(y+csActual+0.5f)};
        const uint8_t* sw=&s_palette[i*4];
        ImU32 pc=IM_COL32(sw[0],sw[1],sw[2],sw[3]);
        dl->AddRectFilled(mn,mx,pc,2.f);
        dl->AddRect(mn,mx,IM_COL32(60,60,70,200),2.f,1.f,0);
        // InvisibleButton per swatch
        ImGui::SetCursorScreenPos(mn);
        ImGui::PushID(i);
        ImGui::InvisibleButton("##sw",ImVec2(mx.x-mn.x,mx.y-mn.y));
        if(ImGui::IsItemClicked(ImGuiMouseButton_Left)){
            memcpy(ctx.brush.color,sw,4);
        }
        if(ImGui::IsItemClicked(ImGuiMouseButton_Right)){
            memcpy(ctx.gradient.c2,sw,4);
        }
        if(ImGui::IsItemHovered())uiTip("%s",_("左键=前景色 右键=背景色"));
        ImGui::PopID();
    }

    // 右侧重叠色块: 前景(左上) 背景(右下) 小幅重叠1/4 (#15222追加: 前景顶边/背景底边
    // 与3行预定义色板区上下对齐; 错位比例同上午形态), 背景块右缘对齐容器右缘(availW-3px)
    float cbXa=gridStart.x+cbX;
    float cbY=gridStart.y;
    float containerBottom=gridStart.y+paletteH;   // 色板区底边(#15222: 背景块与之对齐)
    // 整像素对齐(同上, 防半像素AA发虚)
    auto pxf=[](float v){return (float)std::floorf(v+0.5f);};
    ImVec2 fgMin={pxf(cbXa-fgLeftShift),pxf(cbY)};
    ImVec2 fgMax={pxf(cbXa-fgLeftShift+cbSz),pxf(cbY+cbSz)};
    ImVec2 bgMax={pxf(cbXa+cbSz+overlap-uiPx(3.f)), pxf(containerBottom)};
    ImVec2 bgMin={pxf(bgMax.x-cbSz), pxf(bgMax.y-cbSz)};
    ImU32 grayFrameCol=IM_COL32(120,120,130,200);
    ImU32 fgCol=IM_COL32(ctx.brush.color[0],ctx.brush.color[1],ctx.brush.color[2],ctx.brush.color[3]);
    ImU32 bgCol=IM_COL32(ctx.gradient.c2[0],ctx.gradient.c2[1],ctx.gradient.c2[2],ctx.gradient.c2[3]);
    // 先画背景色(下层) — (#2862) 半透明时透出底色标准棋盘格
    if(ctx.gradient.c2[3]<255)drawColorCheckerUnder(dl,bgMin,bgMax);
    dl->AddRectFilled(bgMin,bgMax,bgCol,2.f);
    dl->AddRect(bgMin,bgMax,grayFrameCol,2.f,1.f,0);
    // 再画前景色(上层) — (#2862) 半透明时透出底色标准棋盘格
    if(ctx.brush.color[3]<255)drawColorCheckerUnder(dl,fgMin,fgMax);
    dl->AddRectFilled(fgMin,fgMax,fgCol,2.f);
    dl->AddRect(fgMin,fgMax,grayFrameCol,2.f,1.f,0);

    // 交互: 左键点击前景色区域→前景色选择器, 左键点击背景色区域→背景色选择器
    // 前景色可点区域(不与背景色重叠的部分)
    ImGui::SetCursorScreenPos(fgMin);
    ImGui::PushID("##fgColorBlock");
    ImGui::InvisibleButton("##fgcb",ImVec2(fgMax.x-fgMin.x,fgMax.y-fgMin.y));
    if(ImGui::IsItemHovered())uiTip("%s",_("前景色"));
    bool fgClicked=ImGui::IsItemClicked(ImGuiMouseButton_Left);
    ImGui::PopID();
    // 背景色可点区域
    ImGui::SetCursorScreenPos(bgMin);
    ImGui::PushID("##bgColorBlock");
    ImGui::InvisibleButton("##bgcb",ImVec2(bgMax.x-bgMin.x,bgMax.y-bgMin.y));
    if(ImGui::IsItemHovered())uiTip("%s",_("背景色"));
    bool bgClicked=ImGui::IsItemClicked(ImGuiMouseButton_Left);
    ImGui::PopID();

    // 交换前景色/背景色 — 色块区右上角矢量图标 (#14297风主示意图):
    // 只画一条双头带箭头小弧线(不重复画色块): 圆心在图标区左下, 弧自上方扫向
    // 右方, 上端箭头朝西北、下端箭头朝正下 — 与示意图朝向/箭头方向一致。
    // 无按钮底/边框(纯图标), 点击交换两色。
    {
        // (#2996) 图标区尺寸常量随色块等比×2/3(相对位置=右上角锚定不变)
        float availX=(bgMax.x-(fgMax.x+uiPx(2.67f))), availY=(bgMin.y-gridStart.y-uiPx(1.33f));
        float icSz=(std::min)((std::max)(uiPx(10.67f),(std::min)(availX,availY)),cbSz*0.8f);
        ImVec2 icMin={bgMax.x-icSz,gridStart.y};

        ImGui::SetCursorScreenPos(icMin);
        ImGui::PushID("##swapFgBg");
        ImGui::InvisibleButton("##swap",ImVec2(icSz,icSz));
        bool swHov=ImGui::IsItemHovered();

        const float PI=3.14159265f,A=PI/180.f;
        ImVec2 C={icMin.x+icSz*0.42f,icMin.y+icSz*0.72f};   // 圆心(图标区左下)
        float R=icSz*0.40f, tk2=(std::max)(1.2f,icSz*0.055f), hs=icSz*0.13f;
        ImU32 arcCol=swHov?IM_COL32(255,255,255,240):IM_COL32(215,218,226,200);
        float a0=285.f,a1=355.f;                            // 上→右 顺时针扫
        dl->PathClear();
        for(int k=0;k<=18;k++){float t=(a0+(a1-a0)*(float)k/18.f)*A;
            dl->PathLineTo({C.x+cosf(t)*R,C.y+sinf(t)*R});}
        dl->PathStroke(arcCol,tk2,0);
        auto head=[&](float deg,float dirx,float diry){     // 端点箭头(方向向量)
            float t=deg*A, x=C.x+cosf(t)*R, y=C.y+sinf(t)*R;
            float nx=-diry, ny=dirx;                        // 法向(箭头底边)
            dl->AddTriangleFilled({x+nx*hs,y+ny*hs},{x-nx*hs,y-ny*hs},
                                  {x+dirx*hs*1.7f,y+diry*hs*1.7f},arcCol);
        };
        float t0=a0*A, t1=a1*A;
        head(a0,-(-sinf(t0)),-cosf(t0));   // 上端: 逆着扫描方向 = 朝西北
        head(a1,-sinf(t1),cosf(t1));       // 下端: 顺着扫描方向 = 朝正下

        if(ImGui::IsItemClicked()){
            uint8_t tmp[4];
            memcpy(tmp,ctx.brush.color,4);
            memcpy(ctx.brush.color,ctx.gradient.c2,4);
            memcpy(ctx.gradient.c2,tmp,4);
            // 前景色alpha≡画笔透明度 (#14072-8)
            ctx.brush.opacity=ctx.brush.color[3]/255.f;
        }
        ImGui::PopID();
    }

    // 移动光标到调色板下方
    ImGui::SetCursorScreenPos({gridStart.x,gridStart.y+paletteH+4.f});
    ImGui::Separator();

    // 统一弹出调色板 (前景/背景色)
    {
        float fgc[4]={ctx.brush.color[0]/255.f,ctx.brush.color[1]/255.f,ctx.brush.color[2]/255.f,ctx.brush.color[3]/255.f};
        if(ColorPopupExternal4("##fgPicker",fgClicked,fgc,_("前景色"))){
            ctx.brush.color[0]=(uint8_t)(fgc[0]*255);
            ctx.brush.color[1]=(uint8_t)(fgc[1]*255);
            ctx.brush.color[2]=(uint8_t)(fgc[2]*255);
            ctx.brush.color[3]=(uint8_t)(fgc[3]*255);
            // (#14072-8) 前景色alpha→画笔透明度同步联动
            ctx.brush.opacity=ctx.brush.color[3]/255.f;
        }
        float bgc[4]={ctx.gradient.c2[0]/255.f,ctx.gradient.c2[1]/255.f,ctx.gradient.c2[2]/255.f,ctx.gradient.c2[3]/255.f};
        if(ColorPopupExternal4("##bgPicker",bgClicked,bgc,_("背景色"))){
            ctx.gradient.c2[0]=(uint8_t)(bgc[0]*255);
            ctx.gradient.c2[1]=(uint8_t)(bgc[1]*255);
            ctx.gradient.c2[2]=(uint8_t)(bgc[2]*255);
            ctx.gradient.c2[3]=(uint8_t)(bgc[3]*255);
        }
    }
}


// 动画设置域: 帧率/全局插值/帧压缩质量/选中帧图层关键帧参数/播放时间轴/元数据
static void renderLeftAnimSettings(EditorContext& ctx){
    // 帧率/全局插值/选中(多选)动画帧图层的插值(与下一帧)/帧时长 + 预览切换
    if(!ctx.animMode)return;
    if(ImGui::CollapsingHeader(_("动画设置"),ImGuiTreeNodeFlags_DefaultOpen)){
        ImGui::Separator();
        {
            float fps=(float)ctx.animFps;
            if(sliderRow("##animFps",&fps,1,60,_("帧率"))){
                ctx.animFps=std::clamp(fps,1.f,60.f);
                ctx.markDirty();
            }
        }
        {
            // (#3067 F5) 全局插值同帧级枚举(UI序{离散,线性,样条,等速,淡入})
            const char* items[]={_("离散"),_("线性"),_("样条"),_("等速"),_("淡入")};
            int idx=frameInterpUiIdx(ctx.animGlobalInterp);
            uisl::Result r;
            if(comboRow("##animGInterp",&idx,items,5,_("全局插值"),&r)){
                ctx.animGlobalInterp=kFrameInterpUiVal[idx];
                ctx.markDirty();
            }
            if(r.hovered)uiTip("%s",_("所有帧的默认插值方式(帧自身可单独覆盖)"));
        }
        // 帧压缩质量(全局压缩质量已并入工具面板"压缩质量"滑条)
        {
            float fq = ctx.frameQuality;
            if(sliderRow("##fcpFQ",&fq,1.f,100.f,_("帧压缩质量"))){
                ctx.frameQuality = fq;
            }
            if(ImGui::IsItemHovered())uiTip("%s",_("保存fcp时动画帧序列(anim.avif)压缩质量\n100=最高质量最大体积"));
        }
        ImGui::Separator();
        // 选中帧图层/动画素材层设置 — (#2974) 帧级属性=帧组级: 选中帧组**全部**层
        // 同步(组内同值, 帧时长/插值/元数据整组统一)
        // (#3053 S2) 双模式: 单选恰1层动画素材层(isAnimationFrame且矢量/曲线层,
        // 未入帧组)→矢量图参数编辑器; 否则帧图层→关键帧参数, 均无→提示。
        // (#3062 F1问题1) 帧图层(frame>=0)优先关键帧参数显示: 每帧1子图层的
        // 帧工程点击选中后必须显示"已选1个帧图层"(素材矢量参数编辑器仅对
        // 未入帧组的素材层生效, 否则单选帧图层被劫持不显示帧数)。
        // 帧图层=帧组归属(frame>=0, 不再要求isAnimationFrame): 帧图层才代表
        // 动画关键帧, 有动画标记的图层是关键帧内部需显示的素材。
        auto sel=ctx.getSelectedIndices();
        Layer* animVec=nullptr;
        if(sel.size()==1){
            int si=sel[0];
            if(si>=0&&si<(int)ctx.layers.size()){
                Layer* l=ctx.layers[si].get();
                if(l&&l->frame<0&&l->isAnimationFrame&&
                   (l->isVectorLayer||l->isCurveLayer)&&!l->curveStyles.empty())
                    animVec=l;
            }
        }
        std::set<int> selFrames;
        for(int si:sel){
            if(si>=0&&si<(int)ctx.layers.size()&&ctx.layers[si]&&ctx.layers[si]->frame>=0)
                selFrames.insert(ctx.layers[si]->frame);
        }
        std::vector<Layer*> selAF;
        for(auto&l:ctx.layers){          // 栈序(组首层在前=底部)
            if(!l||l->frame<0)continue;
            if(selFrames.count(l->frame))selAF.push_back(l.get());
        }
        // (#3062 F1问题1) 已选帧图层数快照(自动化验收: 面板显示"已选N个帧图层")
        s_animSetDbg.selFrames=(int)selFrames.size();
        if(animVec){
            renderAnimVecParams(ctx,*animVec);   // 矢量图参数编辑器
        } else if(selAF.empty()){
            ImGui::TextDisabled("%s",_("未选中帧图层"));
        } else {
            // 多选提示显示"已选n个帧图层"
            {
                char selInfo[96];
                snprintf(selInfo, sizeof(selInfo), _("已选%zu个帧图层"), selFrames.size());
                ImGui::TextUnformatted(selInfo);
            }
            // 插值(与下一帧): 多选统一为第一层的值并同步
            // (#3067 F5) SMIL完整参数集: 0离散 1线性 3样条(带keySplines控制)
            // 4等速 2淡入(fcc扩展保留)
            {
                const char* items[]={_("离散"),_("线性"),_("样条"),_("等速"),_("淡入")};
                int idx=frameInterpUiIdx(selAF[0]->frameInterp);
                if(comboRow("##animFrameInterp",&idx,items,5,_("插值(下一帧)"))){
                    int v=kFrameInterpUiVal[idx];
                    for(auto* l:selAF) l->frameInterp=v;
                    ctx.markDirty();
                }
                if(ImGui::IsItemHovered())
                    uiTip("%s",_("本帧到下一帧的过渡方式\n样条=贝塞尔缓动曲线(可编辑控制值)"));
            }
            // 样条keySplines控制值(仅样条模式): 4控制值滑条+缓动预设
            // 帧i控制值作用于帧i→帧i+1段(与"插值(下一帧)"语义对齐)
            if(selAF[0]->frameInterp==3){
                const char* ids[4]={"##animFSpl0","##animFSpl1","##animFSpl2","##animFSpl3"};
                const char* names[4]={"X1","Y1","X2","Y2"};
                for(int i=0;i<4;i++){
                    float v=selAF[0]->frameSpline[i];
                    if(sliderRow(ids[i],&v,0.f,1.f,names[i])){
                        for(auto* l:selAF) l->frameSpline[i]=v;
                        ctx.markDirty();
                    }
                }
                // 缓动预设(CSS cubic-bezier标准值)
                struct SplinePreset{const char* name;float v[4];};
                static const SplinePreset presets[]={
                    {"ease",{0.25f,0.1f,0.25f,1.f}},
                    {"easeIn",{0.42f,0.f,1.f,1.f}},
                    {"easeOut",{0.f,0.f,0.58f,1.f}},
                    {"easeInOut",{0.42f,0.f,0.58f,1.f}},
                };
                // (#3070 F7) 统一按钮行: 替代裸 avail+SameLine 循环(#3051 临时"预留4个
                // 间距"口径由 buttonRow 的 n×ItemSpacing 预留吸收, 尾随 NewLine 不再需要)
                const char* const presetLabels[]={"ease","easeIn","easeOut","easeInOut"};
                static_assert(sizeof(presets)/sizeof(presets[0])==4,"预设数须与标签数组一致");
                const int presetHit=uisl::buttonRow(presetLabels,4,
                                              _("缓动曲线预设(cubic-bezier标准值)"));
                {   // (#3070 F7) 自动化快照: 最末按钮(easeInOut)中心/宽 → 脚本点击后
                    // 核对 frameSpline=={0.42,0,0.58,1}, 证明 buttonRow 索引分发可用
                    ImVec2 mn=ImGui::GetItemRectMin(),mx=ImGui::GetItemRectMax();
                    s_animSetDbg.presetRow=true;
                    s_animSetDbg.presetX=(mn.x+mx.x)*0.5f;
                    s_animSetDbg.presetY=(mn.y+mx.y)*0.5f;
                    s_animSetDbg.presetW=mx.x-mn.x;
                }
                if(presetHit>=0){
                    for(auto* l:selAF)
                        memcpy(l->frameSpline,presets[presetHit].v,sizeof presets[presetHit].v);
                    ctx.markDirty();
                }
            }
            // 帧时长(秒): 多选统一
            {
                float dur=selAF[0]->frameDelay>0?selAF[0]->frameDelay:0.1f;
                if(sliderRow("##animDur",&dur,0.01f,5.0f,_("帧时长(秒)"))){
                    for(auto* l:selAF) l->frameDelay=dur;
                    ctx.markDirty();
                }
            }
            // 循环次数(#3067 F5 SMIL repeatCount): 无限勾选(默认勾=现状
            // 循环播放); 取消勾=指定次数(播满n轮自动停止回基态)
            {
                bool inf=selAF[0]->frameRepeat<0;
                if(ImGui::Checkbox(_("无限循环"),&inf)){
                    int v=inf?-1:1;
                    for(auto* l:selAF) l->frameRepeat=v;
                    ctx.markDirty();
                }
                if(ImGui::IsItemHovered())
                    uiTip("%s",_("帧动画循环播放次数\n取消勾选后可指定有限次数(播完自动停止)"));
                if(!inf){
                    int n=std::max(1,selAF[0]->frameRepeat);
                    if(sliderIntRow("##animFrameRepeat",&n,1,9999,_("次数"))){
                        for(auto* l:selAF) l->frameRepeat=n;
                        ctx.markDirty();
                    }
                }
            }
            // 叠加(#3067 F5 SMIL additive): 替换=帧值直接生效; 叠加=帧值
            // 加到基础值上(导出additive="sum", 求值器同口径)
            {
                const char* items[]={_("替换"),_("叠加")};
                int idx=selAF[0]->frameAdditive?1:0;
                if(comboRow("##animFrameAdditive",&idx,items,2,_("叠加"))){
                    for(auto* l:selAF) l->frameAdditive=idx;
                    ctx.markDirty();
                }
                if(ImGui::IsItemHovered())
                    uiTip("%s",_("帧属性如何作用: 替换=直接取帧值\n叠加=帧值加到基础值上(SMIL additive=sum)"));
            }
        }
        // ── (#3053 S2) 帧播放时间轴: (#3062 F1问题4) 播放/归零按钮已删除
        // (与"播放"按钮功能重复), 播放统一走下方editorTogglePlayback;
        // slider(#3062 F1问题5"时钟"→"时间")复用svgAnimTime独立时钟,
        // editorSvgAnimTick帧模式分支按各帧时长累计映射帧号, 模回=循环 ──
        {
            const std::vector<float> dur=ctx.animFrameDurations();
            float total=0;
            for(float v:dur)total+=v;
            const bool canPlay=!dur.empty()&&total>0;
            if(canPlay){
                float tF=(float)ctx.svgAnimTime;
                if(ImGui::SliderFloat(_("时间"),&tF,0.f,total,"%.2fs")){
                    ctx.svgAnimTime=tF;
                    g_viewer.needsUpdate=true;   // 暂停态seek: tick映射新帧重绘
                }
                {   // (#3053 S2) 自动化快照: 时间slider rect(中心+宽)
                    ImVec2 mn=ImGui::GetItemRectMin(),mx=ImGui::GetItemRectMax();
                    s_animSetDbg.clockX=(mn.x+mx.x)*0.5f;
                    s_animSetDbg.clockY=(mn.y+mx.y)*0.5f;
                    s_animSetDbg.clockW=mx.x-mn.x;
                }
                if(ImGui::IsItemHovered())
                    uiTip("%s",_("拖动定位播放时钟(按各帧时长映射当前帧)"));
            }
        }
        ImGui::Separator();
        // (#3062 F1问题4) 播放/暂停(v键等效): 帧动画文档=编辑画布帧轮转播放;
        // 非帧动画文档=看图模式预览兜底(原"预览"按钮语义并入, enter/exit保留)
        {
            float btnW=ImGui::GetContentRegionAvail().x;
            const bool framePlay=ctx.animMode&&ctx.animFrameCount()>0;
            // 快捷键从键鼠配置动态获取(editor_preview, 默认V; 空兜底同settings_ui惯例)
            std::string pvSc=keybinds().shortcutForAction("editor_preview");
            if(pvSc.empty())pvSc="V";
            std::string btnLabel=std::string(ctx.svgAnimPlaying?_("暂停"):_("播放"))+" ("+pvSc+")";
            if(ImGui::Button(btnLabel.c_str(),{btnW,0}))
                editorTogglePlayback();
            {   // (#3053 S2) 自动化快照: 播放/暂停按钮中心(ui_click注入用)
                ImVec2 mn=ImGui::GetItemRectMin(),mx=ImGui::GetItemRectMax();
                s_animSetDbg.valid=true;
                s_animSetDbg.playX=(mn.x+mx.x)*0.5f;
                s_animSetDbg.playY=(mn.y+mx.y)*0.5f;
            }
            if(ImGui::IsItemHovered()){
                char pvTip[256];
                snprintf(pvTip,sizeof(pvTip),
                    framePlay?_("播放/暂停当前动画(编辑画布按各帧时长轮转帧)\n按%s键等效切换")
                             :_("预览模式: 看图模式显示fcp图片/动画\n动画帧不叠加, 从选中动画帧起播\n按%s键或点击图片退出"),
                    pvSc.c_str());
                uiTip("%s",pvTip);
            }
        }
        // ── 元数据 — 选中动画帧图层的帧级元数据 (#3065 F4问题2挪至播放按钮后) ──
        // 编辑目标=selAF[0](与插值/时长一致的多选基准层);
        // 保存时随图层frameMetadata写入manifest(frame=animFrameIdx)
        // 播放时: audio条目换曲 / text条目显示为歌词(直到下一帧文本代替)
        // 与全局"元数据"一致的全宽度CollapsingHeader
        // PushID隔离: 与renderInlinePanels全局"元数据"头同窗口, 防ImGui ID冲突
        if(!animVec && !selAF.empty()){
            ImGui::Separator();
            ImGui::PushID("frameMetaHeader");
            // (#15387) 同文件级: 开窗标志置位时强制展开帧级"元数据"头
            if(s_frameMetaUi.textEditIdx >= 0)
                ImGui::GetStateStorage()->SetBool(ImGui::GetID(_("元数据")), true);
            if(ImGui::CollapsingHeader(_("元数据"))){
                renderMetadataItemsList(ctx, selAF[0]->frameMetadata, s_frameMetaUi, selAF[0]);
            }
            ImGui::PopID();
        }
    }
    ImGui::Separator();
}

static void renderLeftPanel(){
    auto&ctx=editorCtx();
    s_animSetDbg = AnimSetPanelDbg{};   // (#3053 S2) 每帧重置(未渲染=零值)
    // 计算统一label宽度: 取所有滑动条label的最大宽度, 保证滑动条等长对齐
    // (#3070 F7) 移到 pw 之前: uisl 行的内在需求宽要用统一标签列宽(见下方 needUisl)
    {
        const char* labels[]={
            _("大小"),_("硬度"),_("透明度"),_("容差"),_("羽化"),_("缩放步进"),
            _("缩放图层"),_("旋转图层"),
            _("曝光"),_("高光"),_("阴影"),_("亮度"),_("对比度"),_("色相"),_("饱和度"),
            _("明度"),_("黑场"),_("白场"),_("Gamma"),_("色温"),_("色调"),
            _("半径"),_("锐化量"),_("噪点量"),_("强度"),_("大小"),_("连续"),
            // 常驻但曾遗漏的 label(右列对齐基准须含全部实际行; uisl 另有
            // max(列宽,实测宽)兜底防超长译文撑宽面板, 此处保证等长对齐)
            _("压缩质量"),_("右键功能"),_("帧时长(秒)"),_("插值(下一帧)")
        };
        float maxW=0;
        for(const char* l:labels){float w=ImGui::CalcTextSize(l).x;if(w>maxW)maxW=w;}
        s_sliderLabelW=maxW+ImGui::GetStyle().ItemSpacing.x+8.f;
    }

    // ── (#3070 F7) 显式单向宽度(反馈环根治核心; 通用模式说明见 panel_snap.h) ──────
    // pw = max(基准, uisl 行需求, 各行登记的内在需求 prev) —— 各项都由文字/图标实测
    // 得出, 与"面板当前宽"无关 → 不存在自引用; 超出 pw 的行按 imgui 口径裁断(旧版
    // AlwaysAutoResize 会把超宽行折算成面板宽度, ε 误差逐帧累加成"疯长")。
    char title[32];snprintf(title,sizeof(title),"%s##EdLeft",_("工具"));
    const ImGuiStyle& sty=ImGui::GetStyle();
    float pw=uiPx(300); // 宽度自适应字号: 基准300px × uiPanelScale (字体放大等比放大防裁切)
    // uisl 行(滑条/下拉)需求: < > 两个微调按钮(ui_slider.cpp: GetFrameHeight()*0.7)
    // + 滑条最小宽(sliderWidth 下限 40, 按字号等比) + 2×间距 + 统一标签列宽(#2947 口径)
    float needUisl=2.f*(ImGui::GetFrameHeight()*0.7f)+uiPx(40.f)
                   +2.f*sty.ItemSpacing.x+s_sliderLabelW+sty.WindowPadding.x*2.f;
    // 按钮行/自然宽链登记的内在需求(uisl::buttonRow → psnap::noteDemand, 取上帧值;
    // 需求只由文字实测得出 → 单帧收敛, 不会逐帧累加)
    pw=std::max(pw,std::max(needUisl,psnap::demandPrev(title)));
    // 不随竖向滚动条加宽: 加了会让 avail/网格方块高与滚动条互为因果(实测 h 1024↔1037
    // 抖动)。行都是 avail 填充口径, 少一条滚动条宽不会裁断内容(buttonRow 还有理想宽钳位)
    // 上限: 再长的译文也不许吃掉大半屏(超出部分裁断, #15200"不再无限撑宽"同口径)
    pw=std::min(pw,std::max(uiPx(300),g_viewer.screenW*0.5f));

    // 高度: 内容理想高(上帧实测)+装饰, 钳到屏内。imgui 的 AlwaysAutoResize 无法只
    // 放开一个轴 —— 该标志使 UpdateWindowManualResize 直接 return, 面板不可拖拽改
    // 宽(#15094-2 图层面板同因同解), 故弃用并显式给尺寸 + 约束里钉死 Y、放开 X。
    const float titleBarH=ImGui::GetFontSize()+sty.FramePadding.y*2.f;
    const float minH=std::max(uiPx(80.f),ImGui::GetFontSize()*4.f);
    const float maxH=std::max(minH,(float)g_viewer.screenH);
    // 高度控制器(余量+死区): 面板内方形网格(色板/笔刷格)尺寸随 avail 变, 竖向滚动条一出现
    // 就把内容理想高压低一条滚动条宽 → "高=内容高"落在二态边界上(实测 h 1013↔1038 逐帧抖)。
    // ①目标高留一条滚动条余量 → 稳态是"无滚动条、avail 恒定、测量自洽";
    // ②一个滚动条幅度内的摆动不改高(死区) → 消除边界二态来回跳;
    // ③超出余量才真变高 → 内容增减仍能正常跟随(单帧生效, 单调收敛)。
    const float sbSlack=sty.ScrollbarSize;
    float ph=s_leftPanelH>0.f?s_leftPanelH:uiPx(400.0f);   // 首帧沿用旧预估高, 下帧按实测收敛
    if(s_toolPanelDbg.contentIdealH>0.f){
        float target=std::min(maxH,s_toolPanelDbg.contentIdealH+sty.WindowPadding.y*2.f
                               +titleBarH+sbSlack);
        if(std::fabs(target-ph)>sbSlack)ph=target;   // 死区: ≤一条滚动条宽的摆动保持原高
        ph=std::clamp(ph,minH,maxH);
    }
    // 上一帧用户正在拖拽 resize → psnap 让位原生 resize(#2651), 本帧不得强设尺寸
    const bool resizingPrev=s_leftPanel.snap.resizingLast;
    // 用户拖宽(会话期保持, #15094-2 惯例); pw 是硬下限(写在约束 min 里, 拖不穿)
    const float maxW=std::max(pw,(float)g_viewer.screenW);
    const float winW=s_leftUserSized?std::clamp(s_leftUserW,pw,maxW):pw;
    // 吸附/跟随/拖拽磁吸: 统一管理器 psnap (#2603)
    psnap::frame(s_leftPanel.snap, {/*snapX*/ s_leftPanel.isLeftSide?2:1, /*snapY*/ 3,
                                    /*freeX*/ -1e9f, /*freeY*/ -1e9f,
                                    /*estW*/ winW, /*estH*/ ph,
                                    /*name*/ "editor_left"});
    ImGui::SetNextWindowSizeConstraints(ImVec2(pw,ph),ImVec2(maxW,ph));
    if(!resizingPrev)ImGui::SetNextWindowSize(ImVec2(winW,ph),ImGuiCond_Always);
    // 工具面板: 宽度=pw(显式, 可拖但不得窄于 pw), 高度=内容自适应, 有标题栏可拖动
    ImGuiWindowFlags wf=ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings;
    if(!ImGui::Begin(title,nullptr,wf)){finishPanelSnap(s_leftPanel);ImGui::End();return;}
    finishPanelSnap(s_leftPanel);
    {   // (#3070 F7) 拖宽采集 + 宽度快照(RPC 检测"是否单调增长")。拖拽按住期间逐帧记录:
        // userResizingWindow 释放当帧即复位, "上一帧在拖"收尾判定抓不到(#2651)
        ImGuiWindow* lw=ImGui::GetCurrentWindowRead();
        if(psnap::userResizingWindow(lw)){
            s_leftUserSized=true;
            s_leftUserW=lw->Size.x;
        }
        s_toolPanelDbg.w=lw->Size.x;
        s_toolPanelDbg.pw=pw;
        s_toolPanelDbg.userSized=s_leftUserSized;
    }

    // 前景/背景色 + 画笔/橡皮/渐变参数持久化 (#14297/#14298): 首帧读回应用,
    // 之后快照比对防抖落盘
    editorToolPrefsTick(ctx);

    // 工具栏: 1行9个按钮, 自适应宽度
    ImGui::Separator();
    {
        // 快捷键tip从键鼠配置动态获取(名称=键鼠配置项目名, 无绑定仅显示名称)
        struct ToolBtn{Tool t;EdIcon ic;const char* name;const char* action;};
        const ToolBtn row[]={
            {Tool::Hand,EDI_Hand,_("平移"),"editor_tool_hand"},
            {Tool::Brush,EDI_Brush,_("画笔"),"editor_tool_brush"},
            {Tool::Eraser,EDI_Eraser,_("橡皮擦"),"editor_tool_eraser"},
            {Tool::Gradient,EDI_Gradient,_("渐变填充"),"editor_tool_gradient"},   // (#2820/#14020) 改名
            {Tool::Text,EDI_Text,_("文本"),nullptr},
            {Tool::Eyedropper,EDI_Picker,_("取色器"),"editor_tool_eyedropper"},
            {Tool::Move,EDI_Move,_("图层编辑"),"editor_tool_move"},
            {Tool::SelectMagic,EDI_SelMagic,_("魔术棒"),"editor_tool_magic"},
            {Tool::Curve,EDI_Curve,_("线框"),nullptr},
        };
        int nTools=sizeof(row)/sizeof(row[0]);
        float spacing=1.f;
        // (#3070 F7) 内在需求宽: n×按钮下限24 + (n-1)×间隙 + 面板左右内边距 —— btnSz
        // 有下限钳位, avail 不足时按钮会被裁(#13502"余量必须>0"), 故进 pw 下限
        psnap::noteDemand(nTools*24.f+(nTools-1)*spacing+ImGui::GetStyle().WindowPadding.x*2.f);
        float availW=ImGui::GetContentRegionAvail().x;
        float btnSz=std::floor((availW-(nTools-1)*spacing)/nTools);
        btnSz=std::clamp(btnSz,24.f,40.f);
        // 检查选中图层是否有锁定: 锁定时禁用Move工具
        bool moveDisabled = ctx.anySelectedLocked();
        // 如果当前是Move工具但图层刚锁定, 自动切换到Hand
        if(moveDisabled && ctx.currentTool==Tool::Move){
            ctx.currentTool=Tool::Hand;
            editorResetInteractionState();
        }
        for(int i=0;i<nTools;i++){
            if(i>0)ImGui::SameLine(0,spacing);
            bool dis = (row[i].t==Tool::Move) && moveDisabled;
            std::string tip=row[i].name;
            if(row[i].action){
                std::string sc=keybinds().shortcutForAction(row[i].action);
                if(!sc.empty())tip+="("+sc+")";
            }
            toolBtn(row[i].t,row[i].ic,tip.c_str(),btnSz,dis);
        }
    }
    // 右键功能下拉框 (常态显示, 默认线框) — 自适应宽度
    {
        const char* rmbTools[]={
            _("线框"),_("画笔"),_("橡皮擦"),_("填充"),_("渐变"),
            _("文本"),_("取色器"),_("魔术棒"),_("左键移动/滚轮缩放"),_("平移")
        };
        const Tool rmbEnums[]={
            Tool::Curve,Tool::Brush,Tool::Eraser,Tool::Fill,Tool::Gradient,
            Tool::Text,Tool::Eyedropper,Tool::SelectMagic,Tool::Move,Tool::Hand
        };
        int rmbIdx=0;
        for(int i=0;i<10;i++){if(s_rightClickTool==rmbEnums[i]){rmbIdx=i;break;}}
        // 下拉行(< > 微调按钮 + 下拉框 + 右侧标签), popupMaxItems=10:
        // 完整显示所有10个选项, 不出现滚动条
        uisl::Opts ro; ro.popupMaxItems=10;
        if(comboRow("##rmbtool",&rmbIdx,rmbTools,10,_("右键功能"),nullptr,&ro)){
            s_rightClickTool=rmbEnums[rmbIdx];
        }
    }
    // 保存路径 + 浏览按钮 + 保存按钮 — 整行自适应宽度
    // (统一保存入口: 所有保存/另存为都经此按钮, 异步带进度动画)
    {
        ImGui::Separator();
        // 高版本 fcc 只读打开 — 常驻状态提示（写功能禁用）
        if (ctx.fcpReadOnly) {
            ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.25f, 1.0f), "%s",
                               _("editor.fcp_newer_readonly"));
            if (ImGui::IsItemHovered())
                // (#2893) 版本号动态 → 稳定身份键(词表已有词条)
                uiTipKey("editor.fcp_newer_readonly", "fcc_version=%d > %d",
                         ctx.fcpFileVersion, compat::kFcpFormatVersion);
        }
        char pathDisp[256];
        strncpy_s(pathDisp, sizeof(pathDisp), s_saveAsPath.c_str(), _TRUNCATE);
        float fp=ImGui::GetStyle().FramePadding.x;
        float browseW = ImGui::CalcTextSize(_("浏览")).x + fp*2;
        float saveIconW = ImGui::GetFrameHeight() + ImGui::GetStyle().FramePadding.y; // 高度满格(含padding)
        float gap=4.f;
        // (#3070 F7) 内在需求宽: 浏览按钮 + 存盘图标按钮 + 2×间隙 + 输入框最小宽
        // (inputW 有 40 下限 → avail 再窄也会溢出, 必须进 pw 下限而非撑宽面板)
        psnap::noteDemand(browseW+saveIconW+gap*2+uiPx(40.f)
                    +ImGui::GetStyle().WindowPadding.x*2.f);
        float availW=ImGui::GetContentRegionAvail().x;
        float inputW=availW - browseW - saveIconW - gap*2;
        inputW=std::max(inputW,40.f);
        ImGui::SetNextItemWidth(inputW);
        ImGui::InputText("##savepath", pathDisp, 256, ImGuiInputTextFlags_EnterReturnsTrue);
        // 手动输入路径: 无法得知webp动画/合并意图 → 重置为自动模式
        if(ImGui::IsItemDeactivatedAfterEdit()) editorSetWebpSaveMode(0);
        s_saveAsPath = pathDisp;
        ImGui::SameLine(0, gap);
        if(ImGui::Button(_("浏览"), {browseW, 0})){
            browseSaveAsPath();
        }
        ImGui::SameLine(0, gap);
        // 另存为图标按钮 (异步保存时显示进度遮罩)
        {
            bool saving = editorIsSaving();
            float saveProgress = editorGetSaveProgress();
            static bool s_saveDoneNotified = false;
            if(!saving && saveProgress >= 1.f) {
                if(!s_saveDoneNotified) {
                    s_saveDoneNotified = true;
                    if(editorSaveSucceeded()) {
                        g_viewer.showToast(_("保存完成"));
                        // fcp保存成功后检测AV1扩展缺失提示(#15149: 另存为插件格式
                        // (PDF等)时工程只是中间载体, 压缩质量提示与用户意图无关 → 不弹)
                        if (editorLastSaveWasFcp() && editorLastPluginWritebackTarget().empty())
                            checkAv1ExtPromptAfterFcpSave();
                        // 本会话保存成功→刷新目标文件基线(自保存的mtime变化不算"文件被改变")
                        std::string savedPath = editorLastSavePath();
                        refreshTargetBaseline(savedPath);
                        // (#15149) 另存为插件可写回格式(PDF 等): savedPath=编辑工程
                        // .fcc(继续编辑同一工程), 用户文档=插件写回目标 → 基线按目标
                        // 刷新并把该文档纳入图片列表(工程路径不切换)
                        std::string wbTarget = editorLastPluginWritebackTarget();
                        if (!wbTarget.empty()) {
                            refreshTargetBaseline(wbTarget);
                            g_viewer.images.addFile(fs::u8path(wbTarget)); // 去重+排序
                            dbgPrint("[editor] #15149 另存插件格式文档: %s\n",
                                     wbTarget.c_str());
                        }
                        // 另存为不同路径 → 当前文件以新路径为准:
                        // sourceImagePath切换 + 新文件加入图片列表(退出编辑看图模式显示新路径文件)
                        if (!savedPath.empty()) {
                            auto& ctx2 = editorCtx();
                            if (!ctx2.sourceImagePath.empty() && savedPath != ctx2.sourceImagePath) {
                                ctx2.sourceImagePath = savedPath;
                                g_viewer.images.addFile(fs::u8path(savedPath)); // 去重+排序(不在列表才加)
                                dbgPrint("[editor] #7425 另存新路径, 当前文件切换: %s\n", savedPath.c_str());
                            }
                            // 看图模式当前文件同步切换到新路径 —
                            // 列表索引+currentSource(视频/音乐面板文件名显示源)指向新文件,
                            // V键预览面板文件名/退出编辑看图/切换上下张 都以新文件为基准
                            {
                                int newIdx = -1;
                                int nImg = (int)g_viewer.images.size();
                                for (int i = 0; i < nImg; i++) {
                                    if (g_viewer.images.source(i) == savedPath) { newIdx = i; break; }
                                }
                                if (newIdx >= 0) {
                                    g_viewer.images.setCurrentIndex(newIdx);
                                    g_viewer.currentSource = savedPath;
                                    dbgPrint("[editor] #7431v 看图模式当前文件: %s (idx=%d)\n",
                                             savedPath.c_str(), newIdx);
                                }
                            }
                            // 工具面板路径同步为已保存路径(下次"保存"直写同一路径)
                            s_saveAsPath = savedPath;
                        }
                    }
                    else {
                        // (#3001) 带失败原因(MP4/WebM 编码/封装诊断), 不再只报"保存失败"
                        std::string serr = editorLastSaveError();
                        g_viewer.showToast(serr.empty()
                            ? _("保存失败")
                            : std::string(_("保存失败: ")) + serr);
                    }
                }
            } else { s_saveDoneNotified = false; }
            // 统一用InvisibleButton做图标按钮(保存中/非保存中都显示图标)
            ImGui::PushID("##saveBtn");
            ImGui::InvisibleButton("##saveBtnIB", ImVec2(saveIconW, ImGui::GetFrameHeight()));
            ImVec2 mn=ImGui::GetItemRectMin(), mx=ImGui::GetItemRectMax();
            ImDrawList*dl=ImGui::GetWindowDrawList();
            bool hov=ImGui::IsItemHovered();
            // 背景
            dl->AddRectFilled(mn,mx,hov?mpBtnHovered(220):eHov(200),4.f);
            // 图标
            ImVec2 center={(mn.x+mx.x)*0.5f,(mn.y+mx.y)*0.5f};
            ImU32 iconCol = (saving || ctx.fcpReadOnly) ? eIcDim(255) : (hov?eIcHi(255):eIc(255));
            drawIcon(dl,EDI_SaveAs,center,saveIconW*0.7f,iconCol);
            // 保存进度遮罩
            if(saving){
                float clearX = mn.x + (mx.x-mn.x)*saveProgress;
                if(clearX < mx.x) dl->AddRectFilled({clearX,mn.y},mx,IM_COL32(0,0,0,128),0);
            }
            // 保存中按钮禁用 — 点击无响应, 只显示进度遮罩+百分比
            // 高版本 fcc 只读 — 同样禁用点击, tooltip 显示升级提示
            if(hov) uiTip("%s", saving
                ? (std::string(_("正在保存")) + " " + std::to_string((int)(saveProgress*100.f)) + "%").c_str()
                : (ctx.fcpReadOnly ? _("editor.fcp_newer_readonly") : _("保存")));
            if(ImGui::IsItemClicked(ImGuiMouseButton_Left) && !saving && !ctx.fcpReadOnly) handleSaveAs();
            ImGui::PopID();
        }
        // 压缩质量: 有损格式(jpg/avif/webm/mp4/fcc图层)保存共用 (0-100, 默认88)
        {
            float q = ctx.globalQuality;
            if(sliderRow("##edSaveQuality",&q,0.f,100.f,_("压缩质量")))
                ctx.globalQuality = q;
            if(ImGui::IsItemHovered())uiTip("%s",_("保存时压缩格式(jpg/avif/webm/mp4/fcc图层)压缩质量\n100=最高质量最大体积 0=体积最小"));
        }
    }
    ImGui::Separator();

    // ── 全局光标选项 (#2963): 十字光标/像素放大, 不限工具全局生效 ──
    // 像素放大=取色器同款鼠标右下5x5放大窗口(全局); 取色模式自动勾选
    // (含右键临时取色—currentTool被临时映射, 行为与取色器原生放大镜一致)
    {
        // (#3070 F7) 同行两勾选框内在需求: 2×(方框+内间距+文字) + 行间距(长译文不裁)
        {
            const float cbx=ImGui::GetFrameHeight()+ImGui::GetStyle().ItemInnerSpacing.x;
            psnap::noteDemand(cbx*2.f+ImGui::CalcTextSize(_("十字光标")).x
                        +ImGui::CalcTextSize(_("像素放大")).x
                        +ImGui::GetStyle().ItemSpacing.x
                        +ImGui::GetStyle().WindowPadding.x*2.f);
        }
        if(ctx.currentTool==Tool::Eyedropper&&!ctx.cursor.pixelZoom)
            ctx.cursor.pixelZoom=true;   // (#2963) 取色模式自动勾选
        if(ImGui::Checkbox(_("十字光标"),&ctx.cursor.crossCursor))
            g_viewer.needsUpdate=true;
        if(ImGui::IsItemHovered())
            uiTip("%s",_("勾选后显示贯穿全图的十字参考线，单像素宽，反色渲染"));
        ImGui::SameLine();
        if(ImGui::Checkbox(_("像素放大"),&ctx.cursor.pixelZoom))
            g_viewer.needsUpdate=true;
        if(ImGui::IsItemHovered())
            uiTip("%s",_("勾选后鼠标右下显示取色器同款5x5像素放大窗口（全局生效，取色模式自动勾选）"));
    }

    // ── 调色板 + 当前颜色 (调色板左, 重叠色块右, 等高) ──
    renderLeftPaletteBlock(ctx);

    // ── 颜色通道过滤: R G B A 勾选框, 绘制操作只影响勾选通道 ──
    {
        ImGui::TextUnformatted(_("颜色通道"));
        ImGui::SameLine();
        struct ChBox{const char* label; bool* v;};
        ChBox boxes[] = {{"R",&ctx.chR},{"G",&ctx.chG},{"B",&ctx.chB},{"A",&ctx.chA}};
        for(int i=0;i<4;i++){
            if(i>0) ImGui::SameLine();
            ImGui::Checkbox(boxes[i].label, boxes[i].v);
            if(ImGui::IsItemHovered())
                uiTip("%s",_("勾选的通道才会被绘制操作修改\n(画笔/橡皮/填充/渐变/文字)\n仅勾选A: 颜色亮度写入A通道\n不勾选A: 笔画强制不透明, 写所有通道"));
        }
    }
    // 当前工具属性
    auto colorEdit=[&](const char*id,uint8_t c[4]){ImVec4 col(c[0]/255.f,c[1]/255.f,c[2]/255.f,c[3]/255.f);ImGui::ColorEdit4(id,(float*)&col);c[0]=(uint8_t)(col.x*255);c[1]=(uint8_t)(col.y*255);c[2]=(uint8_t)(col.z*255);c[3]=(uint8_t)(col.w*255);};
    switch(ctx.currentTool){
    case Tool::Brush:case Tool::Eraser:{
        bool er=ctx.currentTool==Tool::Eraser;
        // 画笔/橡皮参数分离
        float* pSize=er?&ctx.eraser.size:&ctx.brush.size;
        float* pHardness=er?&ctx.eraser.hardness:&ctx.brush.hardness;
        float* pOpacity=er?&ctx.eraser.opacity:&ctx.brush.opacity;
        BrushShape* pShape=er?&ctx.eraser.shape:&ctx.brush.shape;
        // "橡皮擦"标题 (擦除直接作用于选中的未锁定像素图层, 需求#2734-5)
        ImGui::Text("%s",er?_("橡皮擦"):_("画笔"));
        if(!er){
            // (#2830) "画笔"右侧: 矢量图/绑定勾选框
            ImGui::SameLine();
            if(ImGui::Checkbox(_("矢量图"),&ctx.brush.vectorMode)){
                // (#14078) 取消矢量图时同步取消绑定线框(联动)
                if(!ctx.brush.vectorMode){
                    editorCleanupVectorStroke();   // 进行中的矢量笔画中断
                    s_paint.painting=false;s_paint.gpuActive=false;
                    s_paint.gpuLayer=nullptr;s_paint.gpuLayers.clear();
                    if(ctx.brush.bindFrame){
                        ctx.brush.bindFrame=false;
                        editorCancelAllBrushBinds();
                    }
                }
                g_viewer.needsUpdate=true;
            }
            ImGui::SameLine();
            // (#14078) 矢量图未勾选时禁用绑定
            ImGui::BeginDisabled(!ctx.brush.vectorMode);
            if(ImGui::Checkbox(_("绑定"),&ctx.brush.bindFrame)){
                if(ctx.brush.bindFrame)g_viewer.showToast(_("点击线框控制点切换绑定"));
                else editorCancelAllBrushBinds();   // 取消所有绑定(保留参数)
                g_viewer.needsUpdate=true;
            }
            ImGui::EndDisabled();
        }
        ImGui::Separator();
        // (#2996风主令#15220/#15233) "大小"参数域: 下限0; 上限随画布分辨率自动设定=
        // 画布较长边的30%(向下取整到像素, 严格不超出), 且该上限最小为100(极小画布保底)。
        // 画笔与橡皮共用同一动态域, 越界值(旧持久化/RPC/预设)每帧归整入域。
        float szMax=editorBrushSizeMax(ctx);
        *pSize=std::clamp(*pSize,0.f,szMax);
        if(er){
            sliderRow("##es",pSize,0.f,szMax,_("大小"));
            sliderRow("##eh",pHardness,0,1,_("硬度"));
            sliderRow("##eop",pOpacity,0.01f,1,_("透明度"));
        }else{
            // (#2830/#2996) 画笔大小0~画布动态上限(两位小数显示, 微调步进按量程自动对齐10幂);
            // 透明度0~1.0
            auto brushSlider=[](const char*id,float*v,float mn,float mx,
                                const char* label,float step){
                uisl::Opts o;
                o.step=step;o.fmt="%.2f";o.shown=label;
                o.useItemWidth=false;
                o.labelW=s_sliderLabelW>0?s_sliderLabelW:-1.f;
                o.labelPad=8.f;
                uisl::Result res;
                bool changed=uisl::sliderFloat(id,v,mn,mx,o,&res);
                // (#14080-6) 滑条释放=绑定边线参数调节完成(同步后入undo)
                if(res.dragDone)s_bindSnapPending=true;
                return changed;
            };
            if(brushSlider("##bs",pSize,0.f,szMax,_("大小"),0.f))
                *pSize=std::clamp(*pSize,0.f,szMax);
            if(brushSlider("##bh",pHardness,0.f,1.f,_("硬度"),0.f))
                *pHardness=std::clamp(*pHardness,0.f,1.f);
            if(brushSlider("##bop",pOpacity,0.f,1.f,_("透明度"),0.f)){
                *pOpacity=std::clamp(*pOpacity,0.f,1.f);
                // (#14072-8) 透明度参数与前景色alpha通道双向同步联动
                ctx.brush.color[3]=(uint8_t)(*pOpacity*255.f+0.5f);
            }
        }
        // (#14524风主令) 压感勾选框已删除: 压感=大小+透明度同时控制, 比例由
        // 硬度线性插值(硬度0=毛笔只控大小, 硬度1=金刚石只控透明度); 喷枪
        // 完全不受压感控制(叠加纯由时间决定)。见editorRenderLiveGrp渲染链。
        // 4种笔刷形状 - 与工具按钮风格一致的自定义矢量图标按钮
        // (#2996风主令: 方块边长减半; 悬浮时弹独立笔迹预览框=当前参数只改形状)
        ImGui::Separator();
        ImGui::Text("%s",_("笔刷形状"));
        {
            const char* shapeNames[]={_("圆形"),_("斜条"),_("喷枪"),_("粉笔")};
            int btnPerRow=4;
            float gap=2.f;
            // (#2996风主令: 边长减半; #15222追加: 减半后再加大33%)
            float btnSz=(ImGui::GetContentRegionAvail().x-(btnPerRow-1)*gap)/btnPerRow*0.5f*1.33f;
            ImDrawList*dl=ImGui::GetWindowDrawList();
            s_hoveredShape=-1;
            for(int i=0;i<4;i++){
                if(i%btnPerRow>0)ImGui::SameLine(0,gap);
                bool sel=((int)(*pShape)==i);
                ImGui::PushID(200+i);
                ImGui::InvisibleButton("##bs",ImVec2(btnSz,btnSz));
                ImVec2 mn=ImGui::GetItemRectMin(),mx=ImGui::GetItemRectMax();
                bool hov=ImGui::IsItemHovered();
                // 与toolBtn相同的背景风格
                if(sel)dl->AddRectFilled(mn,mx,eSel(220),4.f);
                else if(hov)dl->AddRectFilled(mn,mx,eHov(200),4.f);
                ImVec2 center={(mn.x+mx.x)*0.5f,(mn.y+mx.y)*0.5f};
                drawBrushShapeIcon(dl,center,btnSz*0.7f,i,sel?eIcHi(255):eIc(255));
                if(hov){
                    // 悬浮: 独立笔迹预览框(renderEditorPanels悬浮预览区消费)
                    s_hoveredShape=i;
                    s_hoverShapeParams.sz=*pSize; s_hoverShapeParams.hd=*pHardness;
                    s_hoverShapeParams.op=*pOpacity; s_hoverShapeParams.sh=i;
                    uiTip("%s",shapeNames[i]);
                }
                if(ImGui::IsItemClicked())*pShape=(BrushShape)i;
                ImGui::PopID();
            }
        }
        // 12种预设画笔 - 以实际笔迹为图标, 右键菜单(复原/换画笔), 持久化到fcc.json
        // 悬浮预设时, 弹出独立笔迹预览框显示该预设效果
        if(!s_hoveredPresetValid) {
            s_hoveredPreset = -1;
            s_hoveredPresetValid = true;
        }
        ImGui::Text("%s",_("预设画笔"));
        {
            struct Preset{float sz,hd,op; int sh;};
            // 默认预设(初始值, "复原"时恢复) — shape: 0=圆 1=斜条 2=喷枪 3=扁平
            // 12种差异大: 从硬细到粗柔, 从实心到颗粒, 从不透明到半透
            // 默认预设(初始值, "复原"时恢复) — shape: 0=圆 1=斜条 2=喷枪 3=扁平
            // (#2996: 大小范围下限为0, 上限随画布分辨率; 预设尺寸保持细→粗原梯度,
            // 超出当前上限时应用时归整) 12种差异大: 从硬细到粗柔, 从实心到颗粒, 从不透明到半透
            static const Preset defaultPresets[12]={
                {2, 0.98f, 1.0f, 0},   // 铅笔: 极细极硬
                {5, 0.95f, 1.0f, 0},   // 硬笔: 细硬
                {12,0.8f, 1.0f, 0},    // 钢笔: 中硬
                {25,0.5f, 1.0f, 0},    // 马克笔: 中粗中柔
                {40,0.3f, 0.9f, 0},    // 水彩: 粗柔半透
                {60,0.2f, 0.7f, 0},    // 大刷: 超粗超柔
                {15,0.6f, 0.8f, 1},    // 斜条: 中等斜
                {30,0.9f, 1.0f, 1},    // 扁刷: 粗斜硬
                {25,0.3f, 0.3f, 2},    // 喷枪: 中等喷洒
                {50,0.15f,0.2f, 2},    // 大喷: 粗喷低密度
                {18,0.5f, 0.6f, 3},    // 粉笔: 中等颗粒
                {35,0.85f,0.9f, 3},    // 油画: 粗颗粒高密度
            };
            // 可变预设(从持久化加载或使用默认)
            static Preset presets[12];
            static bool presetsLoaded=false;
            if(!presetsLoaded){
                std::vector<BrushPreset> loaded;
                editorLoadBrushPresets(loaded);
                if(loaded.size()==12){
                    // 版本检测: 旧版持久化数据全部sh==0(圆形), 不含形状信息
                    // → 使用新默认预设(含各种形状)
                    bool allRound=true;
                    for(int i=0;i<12;i++) if(loaded[i].sh!=0){allRound=false;break;}
                    if(allRound){
                        memcpy(presets,defaultPresets,sizeof(presets));
                    }else{
                        for(int i=0;i<12;i++){
                            presets[i]={loaded[i].sz,loaded[i].hd,loaded[i].op,loaded[i].sh};
                        }
                    }
                } else {
                    memcpy(presets,defaultPresets,sizeof(presets));
                }
                presetsLoaded=true;
            }

            int btnPerRow=6;
            int nPresets=12;
            float gap=2.f;
            float btnSz=(ImGui::GetContentRegionAvail().x-(btnPerRow-1)*gap)/btnPerRow;
            ImDrawList*dl=ImGui::GetWindowDrawList();
            s_hoveredPreset = -1;
            for(int i=0;i<nPresets;i++){
                if(i%btnPerRow>0)ImGui::SameLine(0,gap);
                ImGui::PushID(100+i);
                // 纯手动按钮检测(同toolBtn), 不用InvisibleButton
                ImGuiWindow*pw=ImGui::GetCurrentWindow();
                ImGuiID pid=pw->GetID("##preset");
                ImRect pbb(pw->DC.CursorPos,{pw->DC.CursorPos.x+btnSz,pw->DC.CursorPos.y+btnSz});
                ImGui::ItemSize(ImVec2(btnSz,btnSz),0);
                bool pAdded=ImGui::ItemAdd(pbb,pid);
                ImVec2 mn=pbb.Min,mx=pbb.Max;
                bool hov=pAdded&&pbb.Contains(ImGui::GetIO().MousePos);
                bool plclk=hov&&ImGui::IsMouseClicked(ImGuiMouseButton_Left);
                bool prclk=hov&&ImGui::IsMouseClicked(ImGuiMouseButton_Right);
                if(hov) s_hoveredPreset = i;
                // 以实际笔迹作为图标: 用当前前景色渲染真实笔迹纹理
                // (#14072-4) 前景色透明通道参与预览(预设op×前景色alpha=透明融合)
                int iconSize=(int)btnSz;
                renderBrushPreviewTexture(s_presetPreviewCache[i],
                    presets[i].sz, presets[i].hd,
                    presets[i].op*ctx.brush.color[3]/255.f, 1.f,
                    presets[i].sh, ctx.brush.color, iconSize, iconSize, false);
                // 背景: (#3021) 画布主色(半透明=棋盘格为底混合; 提取中=棋盘格)
                drawDomColorBgUnder(dl,mn,mx);
                if(hov)dl->AddRectFilled(mn,mx,IM_COL32(255,255,255,38),4.f);
                // 用clip rect限制笔迹在按钮范围内
                if(s_presetPreviewCache[i].tex != render::INVALID_TEX) {
                    ImTextureID tid=toImTex(s_presetPreviewCache[i].tex);
                    if(tid) dl->AddImage(tid, mn, mx, ImVec2(0,0), ImVec2(1,1));
                }
                // 边框
                dl->AddRect(mn,mx,IM_COL32(100,100,110,180),4.f,1.f,0);
                // 左键: 应用预设到当前画笔 (#2996: 大小归整入当前画布动态域[0,上限])
                if(plclk){
                    ctx.brush.size=std::clamp(presets[i].sz,0.f,szMax);
                    ctx.brush.hardness=presets[i].hd;
                    ctx.brush.opacity=presets[i].op;
                    // (#14072-5) 同步前景色alpha=预设透明度(维持#14072-8
                    // 双向同步不变式, 预览/实际绘制透明度一致)
                    ctx.brush.color[3]=(uint8_t)(presets[i].op*255.f+0.5f);
                    ctx.brush.shape=(BrushShape)presets[i].sh;
                }
                // 右键: 上下文菜单 (不透穿鼠标)
                if(prclk){
                    ImGui::OpenPopup("##presetMenu");
                }
                if(ImGui::BeginPopup("##presetMenu")){
                    ImGui::Text("%s %d",_("预设"),i+1);
                    ImGui::Separator();
                    if(ImGui::MenuItem(_("复原"))){
                        presets[i]=defaultPresets[i];
                        std::vector<BrushPreset> toSave;
                        for(int j=0;j<12;j++) toSave.push_back({presets[j].sz,presets[j].hd,presets[j].op,presets[j].sh});
                        editorSaveBrushPresets(toSave);
                    }
                    if(ImGui::MenuItem(_("换画笔"))){
                        presets[i].sz=ctx.brush.size;
                        presets[i].hd=ctx.brush.hardness;
                        presets[i].op=ctx.brush.opacity;
                        presets[i].sh=(int)ctx.brush.shape;
                        std::vector<BrushPreset> toSave;
                        for(int j=0;j<12;j++) toSave.push_back({presets[j].sz,presets[j].hd,presets[j].op,presets[j].sh});
                        editorSaveBrushPresets(toSave);
                    }
                    ImGui::EndPopup();
                }
                ImGui::PopID();
            }
            if(s_hoveredPreset >= 0) {
                s_hoverPresetParams.sz = presets[s_hoveredPreset].sz;
                s_hoverPresetParams.hd = presets[s_hoveredPreset].hd;
                s_hoverPresetParams.op = presets[s_hoveredPreset].op;
                s_hoverPresetParams.sh = presets[s_hoveredPreset].sh;
            }
        }
        // (#2862) 历史画笔: 预设画笔下方可折叠类别(默认折叠) (#2996: 原"笔迹"区已删除)
        // 显示60格(自动去重): [0]当前画笔(实时) → 当前图片所有矢量线框/曲线
        // 所用画笔(实时自动更新, #14332) → FIFO记录(实际绘画保持20秒未修改
        // 参数/保存时入队, 新的靠前)
        ImGui::Separator();
        {
            static bool s_histOpen = false;   // 默认折叠
            BrushHistEntry cur = brushHistFromCtx(ctx);
            // 显示序列(去重): 当前画笔 → 文档矢量曲线画笔(实时) → FIFO记录
            std::vector<BrushHistEntry> disp;
            disp.reserve(60);
            disp.push_back(cur);
            auto pushUnique=[&](const BrushHistEntry& e){
                for(const auto& x:disp)if(brushHistSame(x,e))return;
                if(disp.size()<60)disp.push_back(e);
            };
            for(const auto& e:brushHistFromCanvas(ctx))pushUnique(e);
            for(const auto& e:s_brushHist)pushUnique(e);
            char head[64];
            snprintf(head,sizeof head,"%s (%d)",_("历史画笔"),(int)disp.size());
            ImGuiTreeNodeFlags hf = s_histOpen ? ImGuiTreeNodeFlags_DefaultOpen : 0;
            s_histOpen = ImGui::CollapsingHeader(head,hf);
            if(s_histOpen){
                int btnPerRow=6;
                float gap=2.f;
                float btnSz=(ImGui::GetContentRegionAvail().x-(btnPerRow-1)*gap)/btnPerRow;
                ImDrawList*dl=ImGui::GetWindowDrawList();
                // 显示序列: [0]=当前画笔(实时) [1..]=文档矢量曲线画笔(实时)→FIFO记录
                for(int i=0;i<(int)disp.size();i++){
                    if(i%btnPerRow>0)ImGui::SameLine(0,gap);
                    const BrushHistEntry* e = &disp[i];
                    bool isCur = (i==0);
                    ImGui::PushID(300+i);
                    // 纯手动按钮检测(同预设画笔), 不用InvisibleButton
                    ImGuiWindow*pw=ImGui::GetCurrentWindow();
                    ImGuiID pid=pw->GetID("##hist");
                    ImRect hbb(pw->DC.CursorPos,{pw->DC.CursorPos.x+btnSz,pw->DC.CursorPos.y+btnSz});
                    ImGui::ItemSize(ImVec2(btnSz,btnSz),0);
                    bool hAdded=ImGui::ItemAdd(hbb,pid);
                    ImVec2 mn=hbb.Min,mx=hbb.Max;
                    bool hov=hAdded&&hbb.Contains(ImGui::GetIO().MousePos);
                    bool hlclk=hov&&ImGui::IsMouseClicked(ImGuiMouseButton_Left);
                    // 以实际笔迹作为图标(该画笔自己的颜色)
                    int iconSize=(int)btnSz;
                    renderBrushPreviewTexture(s_histPreviewCache[i],
                        e->sz, e->hd, e->op, 1.f, e->sh, e->col, iconSize, iconSize, false);
                    // 背景: (#3021) 画布主色(半透明=棋盘格为底混合; 提取中=棋盘格)
                    drawDomColorBgUnder(dl,mn,mx);
                    if(hov)dl->AddRectFilled(mn,mx,IM_COL32(255,255,255,38),4.f);
                    if(s_histPreviewCache[i].tex != render::INVALID_TEX) {
                        ImTextureID tid=toImTex(s_histPreviewCache[i].tex);
                        if(tid) dl->AddImage(tid, mn, mx, ImVec2(0,0), ImVec2(1,1));
                    }
                    // 边框: 当前画笔项=选中色
                    dl->AddRect(mn,mx,isCur?eSel(255):IM_COL32(100,100,110,180),4.f,1.f,0);
                    // 悬浮: 独立笔迹预览框(见renderEditorPanels悬浮预览区)
                    if(hov){
                        s_hoveredHist = i;
                        s_hoverHistEntry = *e;
                        uiTip("%s (%s%.1f %s%.2f %s%.2f)",
                              isCur?_("当前画笔"):_("历史画笔"),
                              _("大小"),e->sz,_("硬度"),e->hd,_("透明度"),e->op);
                    }
                    // 左键: 应用该画笔参数到当前画笔(当前项=自身无操作)
                    if(hlclk && !isCur){
                        ctx.brush.size=e->sz;
                        ctx.brush.hardness=e->hd;
                        ctx.brush.opacity=e->op;   // 与col[3]一致(#14072-8口径)
                        memcpy(ctx.brush.color,e->col,4);
                        ctx.brush.shape=(BrushShape)e->sh;
                        g_viewer.needsUpdate=true;
                    }
                    ImGui::PopID();
                }
            }
        }
        break;}
    case Tool::Fill:
        ImGui::Text("%s",_("油漆桶"));ImGui::Separator();
        ImGui::Text("%s",_("使用前景色"));
        sliderRow("##ft",&ctx.fillParams.tolerance,0,255,_("容差"));
        ImGui::Checkbox(_("连续填充"),&ctx.fillParams.contiguous);break;
    case Tool::Gradient:
        ImGui::Text("%s",_("渐变填充"));ImGui::Separator();   // (#2820/#14020) 标签页改名
        {const char*ty[]={_("线性"),_("径向"),_("角度")};comboRow("##gradType",&ctx.gradient.type,ty,3,_("类型"));}
        ImGui::Text("%s",_("起始色=前景色, 终止色=背景色"));
        break;
    case Tool::Text: {
        // (#2947) 文本图层参数面板: 作用于当前输入焦点文本框(focusTextItem),
        // 无焦点时作为新建文本框的默认参数; 改动即时写回并重烘焙像素缓存。
        // ("输入文字"输入框已删除, 文字在画布文本框内直接编辑)
        ImGui::Text("%s",_("文本"));
        ImGui::Separator();
        fccedit::TextItem* fi = ctx.focusTextItem();
        Layer* fl = (fi && ctx.textParams.focusLayer >= 0 &&
                     ctx.textParams.focusLayer < (int)ctx.layers.size())
                    ? ctx.layers[ctx.textParams.focusLayer].get() : nullptr;
        bool dirty=false, snap=false;
        // (#2952 R8) 参数改动前项态(增量步 oldState; 连改由 HistoryManager coalesce 并一步)
        fccedit::TextItem txBefore; const bool txHasBefore=(fi!=nullptr);
        if(fi) txBefore=*fi;
        auto txSnap=[&]{ if(fi&&fl&&txHasBefore)
                         txPushEditOp(ctx.textParams.focusLayer,ctx.textParams.focusItem,txBefore,*fi); };
        float fs = fi ? fi->fontSizePx : ctx.textParams.fontSize;
        if(sliderRow("##txFs",&fs,1.f,1000.f,_("字号"))){
            // (#16195) 框随字号等比缩放 → 排版(换行/对齐)不变
            if(fi){ const float r=fs/std::max(1.f,fi->fontSizePx);
                     fi->fontSizePx=fs; fi->w*=r; fi->h*=r; }
            ctx.textParams.fontSize=fs; dirty=true; snap=true;
        }
        {   // 字体下拉(#14295 样式, 项0=默认): 同步 fontFamily + fontPath(g_fontFamilies 查路径)
            std::vector<const char*> fonts;
            fonts.reserve(g_fontFamilies.size()+1);
            fonts.push_back(_("默认"));
            for(const auto&f:g_fontFamilies) fonts.push_back(f.name.c_str());
            int fidx=0;
            const std::string& fam = fi ? fi->fontFamily : ctx.textParams.fontFamily;
            for(int i=0;i<(int)g_fontFamilies.size();i++)
                if(g_fontFamilies[i].name==fam){fidx=i+1;break;}
            if(comboRow("##txFont",&fidx,fonts.data(),(int)fonts.size(),_("字体"))){
                std::string nm = fidx<=0?std::string():g_fontFamilies[fidx-1].name;
                if(fi){
                    fi->fontFamily=nm;
                    fi->fontPath.clear(); fi->fontFace=0;
                    resolveItemFontPath(*fi);   // (#2983) FT 权威解析(注册表+face 校验)
                }
                ctx.textParams.fontFamily=nm; dirty=true; snap=true;
            }
        }
        bool itl = fi ? (fi->italic!=0) : (ctx.textParams.italic!=0);
        if(ImGui::Checkbox(_("斜体"),&itl)){ if(fi)fi->italic=itl?1:0; ctx.textParams.italic=itl?1:0; dirty=true; snap=true; }
        bool bol = fi ? (fi->bold!=0) : (ctx.textParams.bold!=0);
        if(ImGui::Checkbox(_("粗体"),&bol)){ if(fi)fi->bold=bol?1:0; ctx.textParams.bold=bol?1:0; dirty=true; snap=true; }
        int wt = fi ? fi->weight : std::max(100,std::min(900,ctx.textParams.weight));
        if(sliderIntRow("##txWeight",&wt,100,900,_("粗细"))){ if(fi)fi->weight=wt; ctx.textParams.weight=wt; dirty=true; snap=true; }
        // (#2983-R5) 排版参数: 字距/行距/换行/对齐(作用于焦点项; 无焦点=新建默认)
        float tls = fi ? fi->letterSpacingPx : ctx.textParams.letterSpacingPx;
        if(sliderRow("##txLs",&tls,-20.f,100.f,_("字距"))){
            if(fi)fi->letterSpacingPx=tls; ctx.textParams.letterSpacingPx=tls; dirty=true; snap=true; }
        float tlh = fi ? fi->lineHeightMul : ctx.textParams.lineHeightMul;
        if(sliderRow("##txLh",&tlh,0.8f,3.f,_("行距"))){
            if(fi)fi->lineHeightMul=tlh; ctx.textParams.lineHeightMul=tlh; dirty=true; snap=true; }
        // (#3011) 换行: "自动换行"勾选框(替代原下拉; wrapMode 0=自动换行 1=不换行)
        {   bool wrap = fi ? (fi->wrapMode==0) : (ctx.textParams.wrapMode==0);
            if(ImGui::Checkbox(_("自动换行"),&wrap)){
                int wm = wrap?0:1;
                if(fi)fi->wrapMode=wm; ctx.textParams.wrapMode=wm; dirty=true; snap=true; } }
        // (#3011) 对齐: 3个圆圈单选项(替代原下拉; 0=左 1=中 2=右)
        {   int al = fi ? fi->textAlign : ctx.textParams.textAlign;
            if(ImGui::RadioButton(_("左对齐"),&al,0)){
                if(fi)fi->textAlign=al; ctx.textParams.textAlign=al; dirty=true; snap=true; }
            ImGui::SameLine();
            if(ImGui::RadioButton(_("居中"),&al,1)){
                if(fi)fi->textAlign=al; ctx.textParams.textAlign=al; dirty=true; snap=true; }
            ImGui::SameLine();
            if(ImGui::RadioButton(_("右对齐"),&al,2)){
                if(fi)fi->textAlign=al; ctx.textParams.textAlign=al; dirty=true; snap=true; } }
        ImGui::Separator();
        float sa = fi ? fi->shadowAngleDeg : ctx.textParams.shadowAngleDeg;
        if(sliderRow("##txShAng",&sa,0.f,360.f,_("阴影方向"))){ if(fi)fi->shadowAngleDeg=sa; ctx.textParams.shadowAngleDeg=sa; dirty=true; snap=true; }
        float sd = fi ? fi->shadowDistPx : ctx.textParams.shadowDistPx;
        if(sliderRow("##txShDist",&sd,0.f,64.f,_("阴影距离"))){ if(fi)fi->shadowDistPx=sd; ctx.textParams.shadowDistPx=sd; dirty=true; snap=true; }
        uint8_t* scol = fi ? fi->shadowColor : ctx.textParams.shadowColor;
        if(uiColorRow("##txShCol",_("阴影色"),scol)){ memcpy(ctx.textParams.shadowColor,scol,4); dirty=true; snap=true; }
        float ow = fi ? fi->outlineWidthPx : ctx.textParams.outlineWidthPx;
        if(sliderRow("##txOlW",&ow,0.f,32.f,_("加边宽度"))){ if(fi)fi->outlineWidthPx=ow; ctx.textParams.outlineWidthPx=ow; dirty=true; snap=true; }
        uint8_t* ocol = fi ? fi->outlineColor : ctx.textParams.outlineColor;
        if(uiColorRow("##txOlCol",_("加边色"),ocol)){ memcpy(ctx.textParams.outlineColor,ocol,4); dirty=true; snap=true; }
        if(dirty){ if(fl)rebakeTextLayer(fl); ctx.markDirty(); g_viewer.needsUpdate=true; if(snap)txSnap(); }
        break;
    }
    case Tool::SelectMagic:
        ImGui::Text("%s",_("魔术棒"));ImGui::Separator();
        sliderRow("##mt",&ctx.magicWand.tolerance,0,255,_("容差"));
        sliderRow("##mf",&ctx.magicWand.feather,0,50,_("羽化"));
        sliderRow("##mp",&ctx.magicWand.precision,0.1f,3.0f,_("粒度"));
        if(ImGui::IsItemHovered())uiTip("%s",_("控制轮廓曲率精度\n值越小→控制点越多(细节丰富)\n值越大→控制点越少(更平滑)"));
        break;
    case Tool::SelectRect:case Tool::SelectEllipse:case Tool::SelectLasso:
        ImGui::Text("%s",_("选择"));ImGui::Separator();
        sliderRow("##sf",&ctx.selectionFeather,0,50,_("羽化"));break;
    case Tool::Move:{
        // ── (#3038) 图层加密(#15382): 选中图层(含组/帧/页面图层)独立密码; 可折叠类别默认折叠, 渲染在水平翻转下方(风主令) ──
        auto renderLayerCryptoCategory = [&ctx]() {
            const std::string& fpath = ctx.sourceImagePath;
            const int cst = editorCryptoSelectionState();
            std::string layHead = _("图层加密");   // 折叠标题带选中加密状态
            if (cst == 2) layHead += _("（选中图层已锁定）");
            else if (cst == 3) layHead += _("（选中含未加密与已锁定图层）");
            else if (cst == 1) layHead += _("（选中图层未加密）");
            if (ImGui::CollapsingHeader((layHead + "##layenc").c_str())) {
            static char s_lpwd[256] = {};
            static char s_lpwd2[256] = {};
            static std::string s_lpwdPath;
            if (s_lpwdPath != fpath) { s_lpwdPath = fpath; s_lpwd[0] = 0; s_lpwd2[0] = 0; }
            if (cst == 0) {
                ImGui::TextDisabled("%s",_("选中图层后可加密(独立密钥, 打开需密码查看)"));
            } else {
                ImGui::InputTextWithHint("##laypwd", _("密码"), s_lpwd, sizeof(s_lpwd),
                                         ImGuiInputTextFlags_Password);
                if (cst == 1 || cst == 3) {
                    ImGui::InputTextWithHint("##laypwd2", _("确认密码"), s_lpwd2, sizeof(s_lpwd2),
                                             ImGuiInputTextFlags_Password);
                    if (ImGui::IsItemHovered()) uiTip("%s",_("两次输入须一致"));
                }
                // (#3070 F7) 按钮链(加密选中 | 移除图层加密 / 解锁选中)自然宽+SameLine:
                // 内在需求=各按钮理想宽+间距(取同时同屏最多的组合) → 进 pw 下限不撑宽
                {
                    const char* const cry[]={_("加密选中"),_("移除图层加密"),_("解锁选中")};
                    float need=0.f;
                    for(const char* c:cry)need+=uisl::btnIdealW(c);
                    psnap::noteDemand(need+2.f*ImGui::GetStyle().ItemSpacing.x
                                +ImGui::GetStyle().WindowPadding.x*2.f);
                }
                ImGui::BeginDisabled(fpath.empty());
                ImGui::BeginDisabled(editorReadOnlyActive());   // 只读: 加密设定禁用(解锁可看)
                if (cst == 1 || cst == 3) {
                    if (ImGui::Button(_("加密选中"))) {
                        std::string err;
                        if (s_lpwd[0] == '\0') err = "请输入密码";
                        else if (std::strcmp(s_lpwd, s_lpwd2) != 0) err = "两次输入的密码不一致";
                        if (err.empty()) {
                            if (editorCryptoEncryptSelected(s_lpwd, err) >= 0) {
                                s_lpwd[0] = 0; s_lpwd2[0] = 0;
                                g_viewer.showToast(_("图层加密已设定，保存后生效"));
                            } else g_viewer.showToast(_(err.c_str()));
                        } else g_viewer.showToast(_(err.c_str()));
                    }
                    if (ImGui::IsItemHovered()) uiTip("%s",_("为选中图层新建密钥槽并加密其像素条目\n动画帧图层的序列条目整条加密(所有帧同步锁定)\n保存后生效"));
                    ImGui::SameLine();
                }
                if (ImGui::Button(_("移除图层加密"))) {
                    std::string err;
                    if (editorCryptoRemoveSelected(err)) g_viewer.showToast(_("已移除图层加密，保存后生效"));
                    else g_viewer.showToast(_(err.c_str()));
                }
                if (ImGui::IsItemHovered()) uiTip("%s",_("取消选中图层的密钥槽(锁定层需先解锁)\n不再使用的槽一并回收"));
                ImGui::EndDisabled();   // 只读门控
                if (cst == 2 || cst == 3) {   // 解锁=查看性操作, 只读模式同样允许
                    if (ImGui::Button(_("解锁选中"))) {
                        std::string err;
                        if (s_lpwd[0] == '\0') err = "请输入密码";
                        else if (editorCryptoUnlockSelected(s_lpwd, err)) { s_lpwd[0] = 0; g_viewer.showToast(_("已解锁选中图层")); }
                        else g_viewer.showToast(_(err.c_str()));
                    }
                    if (ImGui::IsItemHovered()) uiTip("%s",_("输入该图层组的密码解出像素(数据仍受密码保护)"));
                }
                ImGui::EndDisabled();
            }
            ImGui::Separator();
            }
        };

        if(ctx.anySelectedLocked()){
            ImGui::Text("%s",_("图层已锁定"));
            renderLayerCryptoCategory();   // 加密未解锁层仍需可达解锁入口(位置调整后保功能)
            break;
        }
        ImGui::Text("%s",_("左键移动/滚轮缩放/滑动条旋转"));
        if(ImGui::IsItemHovered())uiTip("%s",_("左键拖动=移动图层\n滚轮=缩放图层(以鼠标位置为中心)\n滑动条=旋转图层"));
        ImGui::Separator();
        sliderRow("##lsspeed",&s_layerScaleSpeed,1.f,100.f,_("缩放步进"));
        {
            auto selIndices=ctx.getSelectedIndices();
            if(!selIndices.empty()){
                Layer* al=ctx.activeLayer();
                bool isCurve = al && al->isCurveLayer;
                // curve图层使用独立的累积缩放/旋转状态
                static float s_curveScalePct = 100.f;
                static float s_curveRotDeg = 0.f;
                static int s_curveTrackLayer = -1;
                // 切换图层时重置累积状态
                if(ctx.activeLayerIdx != s_curveTrackLayer){
                    s_curveScalePct = 100.f;
                    s_curveRotDeg = 0.f;
                    s_curveTrackLayer = ctx.activeLayerIdx;
                }

                // 缩放滑动条 (统一实现 uisl): < > 微调按钮 + 滑条 + 右侧标签;
                // 步进对齐10幂(域199→0.1), 落值归整为步进倍数
                // (#3318补接线) dragDone/stepped=滑条落值事件, 矢量图层在落值时烘焙摆放变换
                uisl::Result scaleRes;
                float scalePct, prev;
                if(isCurve){
                    scalePct = s_curveScalePct;
                } else {
                    if(std::abs(al->scaleX-al->scaleY)>0.001f) al->scaleY=al->scaleX;
                    scalePct = al->scaleX*100.f;
                }
                prev = scalePct;
                {
                    uisl::Opts o;
                    o.fmt = "%.1f%%";
                    o.shown = _("缩放图层");
                    o.useItemWidth = false;
                    o.labelW = s_sliderLabelW>0?s_sliderLabelW:-1.f; // 统一标签列宽, 滑条与其他行对齐
                    o.labelPad = 8.f;
                    uisl::sliderFloat("##lsscale", &scalePct, 1.f, 200.f, o, &scaleRes);
                }
                if(std::abs(scalePct-prev)>0.01f){
                    float factor=scalePct/prev;
                    if(isCurve) s_curveScalePct = scalePct;
                    bool anyCurve=false;
                    for(int idx:selIndices){
                        if(idx<0||idx>=(int)ctx.layers.size())continue;
                        Layer* sl=ctx.layers[idx].get();
                        if(sl->isCurveLayer){
                            if(sl->isVectorLayer){
                                // (#3318) 矢量图层: 层摆放变换(继承/动画帧经摆放对账跟随),
                                // 释放时烘焙为矢量自身变换(锚点未动→不触发overlay同步)
                                float pcx=ctx.canvasW*0.5f, pcy=ctx.canvasH*0.5f;
                                float px=sl->effOffX()+sl->w*0.5f-pcx;
                                float py=sl->effOffY()+sl->h*0.5f-pcy;
                                sl->offsetX=pcx+px*factor-sl->w*0.5f-sl->fccOffX;
                                sl->offsetY=pcy+py*factor-sl->h*0.5f-sl->fccOffY;
                                sl->scaleX*=factor;sl->scaleY*=factor;
                                sl->scaleX=std::max(sl->scaleX,0.01f);
                                sl->scaleY=std::max(sl->scaleY,0.01f);
                            } else {
                                anyCurve=true;
                                for(auto&curvePts:sl->curveAnchors){
                                    for(auto&pt:curvePts){
                                        pt.x = 0.5f + (pt.x - 0.5f) * factor;
                                        pt.y = 0.5f + (pt.y - 0.5f) * factor;
                                    }
                                }
                                editorGradPointsScale(*sl,factor);   // (#2820/#14018) 渐变控制点同步
                            }
                        } else {
                            // 普通图层: 以画布中心为中心缩放 (#2735: 与curve锚点缩放
                            // 绕(0.5,0.5)同轴, 多图层缩放保持对齐)
                            // 图层中心(offset+wh/2)绕画布中心缩放, scale=内容绕
                            // 图层中心缩放, 合成效果=整图层绕画布中心等比缩放
                            // (#3046) 中心取有效偏移(视觉位置); 摆放吸收变换, offset不变
                            float pcx=ctx.canvasW*0.5f, pcy=ctx.canvasH*0.5f;
                            float px=sl->effOffX()+sl->w*0.5f-pcx;
                            float py=sl->effOffY()+sl->h*0.5f-pcy;
                            sl->offsetX=pcx+px*factor-sl->w*0.5f-sl->fccOffX;
                            sl->offsetY=pcy+py*factor-sl->h*0.5f-sl->fccOffY;
                            // 2. 缩放图层尺寸
                            sl->scaleX*=factor;sl->scaleY*=factor;
                            sl->scaleX=std::max(sl->scaleX,0.01f);
                            sl->scaleY=std::max(sl->scaleY,0.01f);
                        }
                    }
                    if(anyCurve) syncOverlayFromCurveLayers();
                    ctx.markDirty();
                }
                // 旋转滑动条 (统一实现 uisl; 域360→步进0.1°, 落值归整为0.1°倍数)
                // (#3318补接线) dragDone/stepped=滑条落值事件, 矢量图层在落值时烘焙摆放变换
                uisl::Result rotRes;
                float rotDeg, prevRot;
                if(isCurve){
                    rotDeg = s_curveRotDeg;
                } else {
                    rotDeg = al->rotation;
                }
                prevRot = rotDeg;
                {
                    uisl::Opts o;
                    o.fmt = "%.1f°";
                    o.step = 0.1f;
                    o.shown = _("旋转图层");
                    o.useItemWidth = false;
                    o.labelW = s_sliderLabelW>0?s_sliderLabelW:-1.f; // 统一标签列宽, 滑条与其他行对齐
                    o.labelPad = 8.f;
                    uisl::sliderFloat("##lsrot", &rotDeg, -180.f, 180.f, o, &rotRes);
                }
                if(std::abs(rotDeg-prevRot)>0.01f){
                    if(isCurve) s_curveRotDeg = rotDeg;
                    float deltaRad=(rotDeg-prevRot)*3.14159265358979f/180.f;
                    float cosA=cosf(deltaRad), sinA=sinf(deltaRad);
                    // 归一化坐标旋转需考虑宽高比, 否则非正方形画布会变形
                    float aspect=(float)ctx.canvasW/(float)ctx.canvasH;
                    bool anyCurve=false;
                    for(int idx:selIndices){
                        if(idx<0||idx>=(int)ctx.layers.size())continue;
                        Layer* sl=ctx.layers[idx].get();
                        if(sl->isCurveLayer){
                            if(sl->isVectorLayer){
                                // (#3318) 矢量图层: 层摆放旋转(继承/动画帧经摆放对账跟随),
                                // 释放时烘焙为矢量自身变换(锚点未动→不触发overlay同步)
                                float pcx=ctx.canvasW*0.5f, pcy=ctx.canvasH*0.5f;
                                float px=sl->effOffX()+sl->w*0.5f-pcx;
                                float py=sl->effOffY()+sl->h*0.5f-pcy;
                                sl->offsetX=pcx+px*cosA-py*sinA-sl->w*0.5f-sl->fccOffX;
                                sl->offsetY=pcy+px*sinA+py*cosA-sl->h*0.5f-sl->fccOffY;
                                sl->rotation += (rotDeg - prevRot);
                            } else {
                                anyCurve=true;
                                for(auto&curvePts:sl->curveAnchors){
                                    for(auto&pt:curvePts){
                                        // 归一化→等比坐标(补偿宽高比)→旋转→归一化
                                        float dx=(pt.x-0.5f)*aspect;
                                        float dy=pt.y-0.5f;
                                        pt.x = 0.5f + (dx*cosA - dy*sinA)/aspect;
                                        pt.y = 0.5f + dx*sinA + dy*cosA;
                                    }
                                }
                                editorGradPointsRotateCenter(*sl,deltaRad,aspect);   // (#2820/#14018) 渐变控制点同步
                            }
                        } else {
                            // 普通图层: 以画布中心为中心旋转 (#2735: 与curve锚点旋转
                            // 绕(0.5,0.5)同轴, 多图层旋转保持对齐)
                            // 1. 图层中心(offset+wh/2)绕画布中心旋转后写回offset
                            // (#3046) 中心取有效偏移(视觉位置); 摆放吸收变换, offset不变
                            float pcx=ctx.canvasW*0.5f, pcy=ctx.canvasH*0.5f;
                            float px=sl->effOffX()+sl->w*0.5f-pcx;
                            float py=sl->effOffY()+sl->h*0.5f-pcy;
                            sl->offsetX=pcx+px*cosA-py*sinA-sl->w*0.5f-sl->fccOffX;
                            sl->offsetY=pcy+px*sinA+py*cosA-sl->h*0.5f-sl->fccOffY;
                            // 2. 累加旋转角度(相对旋转, 不覆盖各图层原有角度)
                            // rotation=内容绕图层中心自转, 与offset公转合成=绕画布中心
                            sl->rotation += (rotDeg - prevRot);
                        }
                    }
                    if(anyCurve) syncOverlayFromCurveLayers();
                    ctx.markDirty();
                }
                // ── (#3318补接线) 缩放/旋转滑条落值(dragDone=拖动释放, stepped=微调
                // 步进): 矢量图层把摆放变换(placement: offset/rotation/scale)烘焙为
                // 矢量自身变换(锚点+渐变控制点+线宽), 使贝塞尔曲线overlay与已应用
                // placement的渲染对齐(渲染quad MVP含placement而overlay几何不含, 不烘焙
                // 则锚点停留原位)。烘焙链含继承下游对账, 层=权威重建overlay; 超界(bbox
                // 超出画布)时保留摆放(#3318既有语义)。──
                {
                    bool bakeEvt = (rotRes.dragDone || scaleRes.dragDone);   // 落值(释放)
                    bool bakeStep = (rotRes.stepped || scaleRes.stepped);    // 微调步进(连发仅烘焙不入undo)
                    if(bakeEvt || bakeStep){
                        bool anyVec=false;
                        for(int idx:selIndices){
                            if(idx<0||idx>=(int)ctx.layers.size())continue;
                            Layer* sl=ctx.layers[idx].get();
                            if(sl->isCurveLayer && sl->isVectorLayer){
                                editorVectorBakePlacementChainSync(idx);   // 烘焙+overlay重建
                                anyVec=true;
                            }
                        }
                        if(anyVec){
                            ctx.markDirty();g_viewer.needsUpdate=true;
                            if(bakeEvt) pushHistorySnapshot();   // (#14080-6) 矢量操作纳入undo/redo
                        }
                    }
                }
                // ── (#3046) offset偏移 X/Y 数字输入: 图层在更大画布合成空间的附加平移 ──
                // 选中图层(含组行=递归全选成员): 显示=组首层(sel[0])代表值(同帧时长模式),
                // 编辑=DELTA同步全部选中层(组offset累积作用于各子层, 相对布局保持;
                // 页面图层/帧图层同口径)。与move工具摆放(offsetX/Y)独立持久化(fcc_offX/Y)。
                {
                    Layer* rep = nullptr;
                    for (int idx : selIndices) {
                        if (idx >= 0 && idx < (int)ctx.layers.size() && ctx.layers[idx]) {
                            rep = ctx.layers[idx].get();   // 组首层=最低栈索引(栈序首现)
                            break;
                        }
                    }
                    if (rep) {
                        float offX = rep->fccOffX, offY = rep->fccOffY;
                        bool chX = uiNumInputRow("##EdLayerOffX", _("偏移 X"), &offX, "%.1f");
                        bool chY = uiNumInputRow("##EdLayerOffY", _("偏移 Y"), &offY, "%.1f");
                        if ((chX || chY) && (std::abs(offX - rep->fccOffX) > 1e-4f ||
                                             std::abs(offY - rep->fccOffY) > 1e-4f)) {
                            float dX = offX - rep->fccOffX, dY = offY - rep->fccOffY;
                            for (int idx : selIndices) {
                                if (idx < 0 || idx >= (int)ctx.layers.size()) continue;
                                Layer* sl = ctx.layers[idx].get();
                                if (!sl || sl->cryptoLocked) continue;
                                sl->fccOffX += dX;
                                sl->fccOffY += dY;
                            }
                            ctx.markDirty();
                            g_viewer.needsUpdate = true;   // 实时生效(下一帧重绘)
                        }
                        if (ImGui::IsItemHovered())
                            uiTip("%s", _("offset偏移: 图层在更大画布合成空间的附加平移(像素)\n多个不同offset图层可组合成更大图; 选中组行时整体平移全部子图层"));
                    }
                }
                // 水平/垂直翻转 (#3070 F7) 统一按钮行: 等宽填满+自动预留n个间距+i18n
                // (按钮先提交, 行为按返回索引分发; 内在宽需求由 buttonRow 登记)
                const char* const flipLabels[]={"水平翻转##EdFlipLayer","垂直翻转"};
                const int flipHit=uisl::buttonRow(flipLabels,2);
                if(flipHit==0){
                    bool anyCurve=false;
                    for(int idx:selIndices){
                        if(idx<0||idx>=(int)ctx.layers.size())continue;
                        Layer* sl=ctx.layers[idx].get();
                        if(sl->isCurveLayer){
                            anyCurve=true;
                            for(auto&curvePts:sl->curveAnchors){
                                for(auto&pt:curvePts){pt.x=1.f-pt.x;}
                            }
                            editorGradPointsFlip(*sl,true);   // (#2820/#14018) 渐变控制点同步
                        } else {
                            for(int y=0;y<sl->h;y++){
                                uint8_t*r=sl->rowPtr(y);
                                for(int x=0;x<sl->w/2;x++)
                                    for(int c2=0;c2<4;c2++)std::swap(r[x*4+c2],r[(sl->w-1-x)*4+c2]);
                            }
                            if(sl->hasEraseMask()){
                                for(int y=0;y<sl->h;y++){
                                    uint8_t*r=sl->eraseMask.data()+(size_t)y*sl->w;
                                    for(int x=0;x<sl->w/2;x++)std::swap(r[x],r[sl->w-1-x]);
                                }
                                sl->maskTexDirty=true;sl->invalidateMaskDirtyRect();
                            }
                            sl->texDirty=true;
                            sl->markFullChange(); // undo增量: 翻转全图
                        }
                    }
                    if(anyCurve) syncOverlayFromCurveLayers();
                    ctx.markDirty();pushHistorySnapshot();
                }
                if(flipHit==1){
                    bool anyCurve=false;
                    for(int idx:selIndices){
                        if(idx<0||idx>=(int)ctx.layers.size())continue;
                        Layer* sl=ctx.layers[idx].get();
                        if(sl->isCurveLayer){
                            anyCurve=true;
                            for(auto&curvePts:sl->curveAnchors){
                                for(auto&pt:curvePts){pt.y=1.f-pt.y;}
                            }
                            editorGradPointsFlip(*sl,false);   // (#2820/#14018) 渐变控制点同步
                        } else {
                            for(int y=0;y<sl->h/2;y++){
                                uint8_t*r1=sl->rowPtr(y),*r2=sl->rowPtr(sl->h-1-y);
                                std::swap_ranges(r1,r1+sl->w*4,r2);
                            }
                            if(sl->hasEraseMask()){
                                for(int y=0;y<sl->h/2;y++){
                                    uint8_t*r1=sl->eraseMask.data()+(size_t)y*sl->w;
                                    uint8_t*r2=sl->eraseMask.data()+(size_t)(sl->h-1-y)*sl->w;
                                    std::swap_ranges(r1,r1+sl->w,r2);
                                }
                                sl->maskTexDirty=true;sl->invalidateMaskDirtyRect();
                            }
                            sl->texDirty=true;
                            sl->markFullChange(); // undo增量: 翻转全图
                        }
                    }
                    if(anyCurve) syncOverlayFromCurveLayers();
                    ctx.markDirty();pushHistorySnapshot();
                }
            }
            // (#3052 S1-继承核心) 继承下拉框: 单选图层时显示 — 物化继承同类型图层
            // 内容(候选排除自身+继承链上游防环), 每帧对账跟随上游变化; 自身修改→
            // 差异保留。选"不继承"=数据保留(塌实化)。
            if (selIndices.size() == 1) {
                const int li = selIndices[0];
                Layer* il = (li >= 0 && li < (int)ctx.layers.size()) ? ctx.layers[li].get() : nullptr;
                if (il) {
                    // 类型键: normal=0 mask=1 curve(含矢量)=2 text=4 image=5(同类才候选)
                    auto layerTypeKeyOf = [](const Layer* l) -> int {
                        if (l->isTextLayer) return 4;
                        if (l->isCurveLayer) return 2;
                        if (l->isMaskLayer) return 1;
                        if (l->pdfImage) return 5;
                        return 0;
                    };
                    const int myType = layerTypeKeyOf(il);
                    std::vector<std::string> items;
                    std::vector<uint32_t> ids;
                    items.push_back(_("不继承"));
                    ids.push_back(0);
                    {
                        // 继承链上游histId集(防环: 不允许选回自己的上游)
                        std::vector<uint32_t> upstream;
                        for (uint32_t up = il->inheritId; up != 0 && upstream.size() < 64;) {
                            upstream.push_back(up);
                            Layer* ul = ctx.findLayerByHistId(up);
                            if (!ul) break;
                            up = ul->inheritId;
                        }
                        for (int k = 0; k < (int)ctx.layers.size(); k++) {
                            Layer* cl = ctx.layers[k] ? ctx.layers[k].get() : nullptr;
                            if (!cl || k == li) continue;
                            if (layerTypeKeyOf(cl) != myType) continue;
                            if (std::find(upstream.begin(), upstream.end(), cl->histId) != upstream.end())
                                continue;
                            if (cl->cryptoLocked) continue;   // 锁定态无内容可继承
                            if (!cl->isTextLayer && !cl->isCurveLayer && cl->pixels.empty())
                                continue;                     // 像素未载入(惰性层)
                            items.push_back(cl->name);
                            ids.push_back(cl->histId);
                        }
                        // 当前继承目标可解析但非候选(如类型变化) → 追加显示其名
                        if (il->inheritId) {
                            Layer* cur = ctx.findLayerByHistId(il->inheritId);
                            if (cur && std::find(ids.begin(), ids.end(), il->inheritId) == ids.end()) {
                                items.push_back(cur->name);
                                ids.push_back(cur->histId);
                            }
                        }
                    }
                    int cur = 0;
                    for (size_t k = 0; k < ids.size(); k++)
                        if (ids[k] == il->inheritId) { cur = (int)k; break; }
                    std::vector<const char*> itemPtrs;
                    itemPtrs.reserve(items.size());
                    for (auto& s : items) itemPtrs.push_back(s.c_str());
                    int sel = cur;
                    if (comboRow("##EdInherit", &sel, itemPtrs.data(), (int)itemPtrs.size(), _("继承"))) {
                        if (sel <= 0 || (size_t)sel >= ids.size()) {
                            // 不继承: 数据保留(塌实化), 快照对置0
                            il->inheritId = 0;
                            il->inheritSrcSig = il->inheritOwnSig = 0;
                            il->inheritSrcLook = il->inheritOwnLook = 0;
                            memset(il->inheritSrcXf, 0, sizeof(il->inheritSrcXf));
                            memset(il->inheritOwnXf, 0, sizeof(il->inheritOwnXf));
                            ctx.markDirty();
                            pushHistorySnapshot();
                        } else if (editorLayerSetInherit(ctx, li, ids[sel])) {
                            ctx.markDirty();
                            pushHistorySnapshot();
                            // (#3318) 物化拷贝改层锚点: 须层=权威重建overlay,
                            // 否则每帧overlay→层回写覆盖物化内容(#3052既有洞)
                            syncOverlayFromCurveLayers();
                        }
                    }
                }
            }
        }
        renderLayerCryptoCategory();   // (#3038风主令) 渲染于水平/垂直翻转按钮下方, 默认折叠
        break;}
    case Tool::Curve:{
        ImGui::Text("%s",_("线框"));
        ImGui::SameLine(0,20); // 间隔20像素
        ImGui::Checkbox(_("矩形线框 ( Ctrl )"),&ctx.curve.rectMode);
        if(ImGui::IsItemHovered())uiTip("%s",_("开启后绘制矩形线框(4角直线边框)\n也可按住Ctrl键临时强制矩形线框"));
        // (#2820/#14009-3) "反相（Shift）"勾选框已删除(反相只通过右键菜单和快捷键切换),
        // Shift键功能=矢量渐变填充; (#14009-4) 曲线精度滑条已删除(精度自动计算)
        ImGui::Separator();
        // (#2820/#14009-3) 矢量图模式开启时提示Shift+左键=渐变填充
        bool anyVecSel=false;
        for(int idx:ctx.getSelectedIndices()){
            if(idx<0||idx>=(int)ctx.layers.size())continue;
            Layer*cl=ctx.layers[idx].get();
            if(cl&&cl->isCurveLayer&&cl->isVectorLayer){anyVecSel=true;break;}
        }
        ImGui::Text("%s",anyVecSel?_("左键画线框，Shift+左键 渐变填充"):_("左键画线框"));

        // ── (#14079) 切换矢量图按钮(替代原"矢量图模式"折叠栏/开启勾选框) ──
        ImGui::Separator();
        {
            std::vector<Layer*> tgt;   // 目标=选中且未锁定的线框图层(文字蒙版层不参与)
            for(int idx:ctx.getSelectedIndices()){
                if(idx<0||idx>=(int)ctx.layers.size())continue;
                Layer* cl=ctx.layers[idx].get();
                if(cl&&cl->isCurveLayer&&!cl->isTextMask&&!cl->locked)tgt.push_back(cl);
            }
            if(tgt.empty()){
                ImGui::TextDisabled("%s",_("未选中线框图层"));
            } else {
                for(auto*cl:tgt)alignCurveMeta(*cl);
                bool anyOn=false;for(auto*cl:tgt)if(cl->isVectorLayer){anyOn=true;break;}
                // (#14072-7) 按钮名固定"切换矢量图"(不显示开/关状态字)
                if(ImGui::Button(_("切换矢量图"))){
                    for(auto*cl:tgt){
                        // (#14078-5) 转矢量=标准名改"矢量图<id>"; (#14080-3) 切回普通=标准名
                        // 改回"线框<id>"; 手动改过名的图层(非标准形式)绝不自动改名(#14083 i18n)
                        if(!anyOn){
                            if(!cl->isVectorLayer&&isStdLayerName(_("线框"),cl->name))
                                cl->name=ctx.ensureUniqueName(layerPagePrefix(cl->page)+
                                    nextVectorLayerName(ctx,true),-1);   // (#2944 保留页前缀)
                            // (#14072-7) 转矢量且线框无边线数据(size<=0.01=纯蒙版线框)
                            // → 用当前画笔参数初始化所有线框边线样式
                            for(auto&st:cl->curveStyles)
                                if(st.size<=0.01f)st=vectorStyleFromBrush(ctx);
                        }else if(isStdLayerName(_("矢量图"),cl->name)){
                            cl->name=ctx.ensureUniqueName(layerPagePrefix(cl->page)+
                                nextVectorLayerName(ctx,false),-1);   // (#2944 保留页前缀)
                        }
                        cl->isVectorLayer=!anyOn;
                    }
                    // (#2921) 切换=隐式像素蒙版(矢量渲alpha)与线框光栅化的
                    // 语义切换: 置脏立即重建蒙版与派生选区
                    s_curveMaskDirty=true;
                    ctx.markDirty();pushHistorySnapshot();g_viewer.needsUpdate=true;
                }
                if(ImGui::IsItemHovered())uiTip("%s",_("切换选中线框图层的矢量图渲染状态\n转矢量=纯GPU矢量渲染(边线, 渐变填充), 图层自动命名\"矢量图<id>\"; 无边线数据的线框用当前画笔参数\n切回=普通线框(蒙版语义不变)"));
                // (#14080) 渐变填充状态无提示: 渐变双色(前景/背景色)透明度都为0=清除渐变
            }
        }
        break;}
    case Tool::Hand:{
        ImGui::Text("%s",_("平移"));
        if(ImGui::IsItemHovered())uiTip("%s",_("左键拖动平移画布\n滚轮缩放画布"));
        ImGui::Separator();
        // ── (#3038) 文件加密(#15379 原生全加密) + 只读模式(#15380): 可折叠类别, 默认折叠(风主令) ──
        const std::string& fpath = ctx.sourceImagePath;
        fcp::crypto::DocSecurity sec;
        if (!fpath.empty()) fcp::crypto::loadDocSecurity(fpath, &sec);
        const bool hasSec = !fpath.empty() && fcp::crypto::getDocSecurity(fpath, sec);
        const bool unlocked = !fpath.empty() && fcp::crypto::isSlotUnlocked(fpath, 0);
        std::string encHead = _("文件加密");   // 折叠标题带加密状态(收起时仍可见概况)
        if (sec.fullEnc) encHead += sec.hasMaster() ? _("（全加密：已设定）") : _("（全加密：待保存）");
        else if (sec.hasMaster()) encHead += _("（已设密码）");
        else if (hasSec) encHead += _("（有图层密钥）");
        if (ImGui::CollapsingHeader((encHead + "##encsec").c_str())) {
            static char s_encPwd[256] = {};
            static char s_encPwd2[256] = {};
            static std::string s_encPwdPath;
            if (s_encPwdPath != fpath) {
                s_encPwdPath = fpath; s_encPwd[0] = 0; s_encPwd2[0] = 0;
            }
            ImGui::InputTextWithHint("##encpwd", _("密码"), s_encPwd, sizeof(s_encPwd),
                                     ImGuiInputTextFlags_Password);
            if (!sec.hasMaster()) {
                ImGui::InputTextWithHint("##encpwd2", _("确认密码"), s_encPwd2, sizeof(s_encPwd2),
                                         ImGuiInputTextFlags_Password);
                if (ImGui::IsItemHovered()) uiTip("%s", _("两次输入须一致"));
            }
            // (#3070 F7) 同行三按钮(设定/修改密码 | 解锁 | 移除加密)自然宽链内在需求
            psnap::noteDemand(std::max(uisl::btnIdealW(_("修改密码")),uisl::btnIdealW(_("设定加密")))
                        +uisl::btnIdealW(_("解锁"))+uisl::btnIdealW(_("移除加密"))
                        +2.f*ImGui::GetStyle().ItemSpacing.x
                        +ImGui::GetStyle().WindowPadding.x*2.f);
            const bool ro = editorReadOnlyActive();
            ImGui::BeginDisabled(ro || fpath.empty());
            if (ImGui::Button(sec.hasMaster() ? _("修改密码") : _("设定加密"))) {
                std::string err;
                if (!sec.hasMaster() && std::strcmp(s_encPwd, s_encPwd2) != 0) err = "两次输入的密码不一致";
                if (err.empty() && s_encPwd[0] == '\0') err = "请输入密码";
                if (err.empty() && fcp::crypto::setSlotPassword(fpath, 0, s_encPwd, err)) {
                    fcp::crypto::getDocSecurity(fpath, sec);
                    sec.fullEnc = true;                       // 原生全加密: 保存时全部条目入slot0
                    fcp::crypto::setDocSecurity(fpath, sec);
                    ctx.backupDirty = true;                   // 加密设定不受只读门控(此处已禁只读)
                    s_encPwd[0] = 0; s_encPwd2[0] = 0;
                    g_viewer.showToast(_("加密已设定，保存后生效"));
                } else g_viewer.showToast(_(err.c_str()));
            }
            if (ImGui::IsItemHovered()) uiTip("%s", _("全部内容条目加密(AES-256-GCM, Argon2id派生主密钥)\n打开需密码; 保存后生效"));
            ImGui::SameLine();
            if (ImGui::Button(_("解锁"))) {
                std::string err;
                if (s_encPwd[0] == '\0') err = "请输入密码";
                if (!sec.hasMaster()) err = "此文件没有加密信息";
                if (err.empty() && fcp::crypto::unlockPassword(fpath, s_encPwd, 0, err)) {
                    s_encPwd[0] = 0;
                    g_viewer.showToast(_("已解锁"));
                } else g_viewer.showToast(_(err.c_str()));
            }
            ImGui::SameLine();
            if (ImGui::Button(_("移除加密"))) {
                std::string err;
                if (!sec.hasMaster()) err = "此文件没有加密信息";
                if (err.empty() && !unlocked) {
                    if (s_encPwd[0] == '\0') err = "请输入密码";
                    else if (!fcp::crypto::unlockPassword(fpath, s_encPwd, 0, err)) g_viewer.showToast(_(err.c_str()));
                }
                if (err.empty() && (unlocked || fcp::crypto::isSlotUnlocked(fpath, 0))) {
                    fcp::crypto::removeSlotPassword(fpath, 0);   // 主槽清除(fullEnc一并复位)
                    fcp::crypto::getDocSecurity(fpath, sec);
                    sec.fullEnc = false; sec.readOnly = false;
                    fcp::crypto::setDocSecurity(fpath, sec);
                    ctx.backupDirty = true;
                    s_encPwd[0] = 0;
                    g_viewer.showToast(_("加密已移除，保存后生效"));
                } else if (!err.empty()) g_viewer.showToast(_(err.c_str()));
            }
            if (ImGui::IsItemHovered()) uiTip("%s", _("移除主密码与全加密标记(需当前密码)\n图层密钥槽须先全部移除"));
            ImGui::EndDisabled();
            // ── 只读模式(#15380): 勾选/取消都需主密码 ──
            {
                bool roChk = sec.readOnly;
                ImGui::BeginDisabled(!sec.hasMaster());
                if (ImGui::Checkbox(_("只读"), &roChk)) {
                    std::string err;
                    bool okKey = unlocked || (s_encPwd[0] != '\0' && fcp::crypto::unlockPassword(fpath, s_encPwd, 0, err));
                    if (!okKey) {
                        if (err.empty()) err = "请输入密码";
                        g_viewer.showToast(_(err.c_str()));
                    } else {
                        sec.readOnly = roChk;
                        fcp::crypto::setDocSecurity(fpath, sec);
                        std::vector<uint8_t> sb;
                        fcp::crypto::buildSecurity(sec, sb);
                        if (fcp::writeFcpSecurityEntry(fpath, sb)) {
                            ctx.readOnlyMode = roChk;          // 只读只改安全头: 即时落盘免整档重写
                            s_encPwd[0] = 0;
                            g_viewer.showToast(roChk ? _("只读模式已开启") : _("只读模式已取消"));
                        } else {
                            g_viewer.showToast(_("写入失败"));
                        }
                    }
                }
                if (ImGui::IsItemHovered()) uiTip("%s", _("禁止一切修改(画布编辑/图层/元数据/保存)\n勾选与取消都需要输入密码"));
                ImGui::EndDisabled();
            }
        }
        break;}

    default:ImGui::Text("%s",_("无属性"));break;
    }
    ImGui::Separator();

    // ── 动画设置 (动画模式时显示) ──
    renderLeftAnimSettings(ctx);

    // 内联面板 (调光调色/滤镜/画布/AI) — 默认显示且折叠，嵌入工具面板
    renderInlinePanels();
    {   // (#3070 F7) 单向尺寸来源: 面板宽恒由 pw 给出(内容理想宽不得反撑, 反馈环已斩断);
        // 高度只把本帧内容理想高交给下帧的控制器(ph 处"余量+死区"负责消化滚动条↔网格耦合)
        ImGuiWindow* lw=ImGui::GetCurrentWindowRead();
        s_toolPanelDbg.contentIdealH=lw->ContentSizeIdeal.y;
        s_toolPanelDbg.contentIdealW=lw->ContentSizeIdeal.x;
        s_toolPanelDbg.scrollY=lw->ScrollbarY;
        s_leftPanelH=ph;
    }
    ImGui::End();
}

// ============================================================================
// 右面板: 图层面板 (吸附图片右边缘)
// 布局: [可见性图标] [编辑图标] [缩略图] [名称/编辑按钮(矢量图标)]
// 选中图层: 加亮边框, 缩略图右侧显示编辑按钮(上移/下移/合并/删除 — 全矢量图标)
// ============================================================================
// ── 图层列表触摸式手势状态机 (#15094) ──
// 短按拖动 = 滚动列表(跟手 + 惯性 fling, 移动平台体验); 长按(≥kLstArmDelay)
// 进入 armed → 再移动即"图层拖动"(自绘 ghost + 橙色目标指示线, 不再用 ImGui
// DragDrop: 行不再是拖放目标)。二者互斥: armed 后位移不再触发滚动手势。
// 行点击(选中/可见性/锁定/动画帧)延迟到释放帧执行, 被滚动/拖动吞掉 ——
// 手势绝不误改 activeLayer/可见性。
struct LstSample { float y; double t; };
struct LayerListGesture {
    bool    pressed=false;   // raw LMB down latched from a row
    bool    active=false;    // slop passed (vertical dominant) → scroll gesture
    float   pressX=0, pressY=0;
    double  pressT=0;        // arm timing base
    float   pressScroll=0;   // Scroll.y at press
    bool    suppressClick=false; // gesture ended → eat this release's click
    // deferred click captured at press (executed on release if not gestured)
    int     clickRow=-1;
    int     clickKind=0;     // 0=select 1=vis 2=lock 3=animframe 4=link(多选)
    int     clickPage=-1;    // (#2955) 页行目标页号(clickKind 5/6/7 用)
    bool    clickCtrl=false, clickShift=false;
    std::vector<LstSample> hist; // velocity samples
    // (#15094-4) 长按激活的图层拖动(移动位置)
    bool    dragMode=false;  // armed + 位移>slop → 拖动中
    int     dragFrom=-1;     // 被拖图层栈索引
    bool    dragCommit=false;// 释放帧: 提交移动到上次算出的目标槽
    // (#15099-3) 长按页行主体 → 整页拖动(块移动页组)
    int     dragPg=-1;       // 被拖页 id(kind==0 主体才可拖; 无层页不可拖)
    bool    pgDrag=false;    // 整页拖动中(与图层拖动互斥)
    bool    pgCommit=false;  // 释放帧: 提交页块移动到上次算出的边界
};
static LayerListGesture s_lst;
static float  s_lstFlingVel = 0.f;   // px/s while flinging (+ = down)
static double s_lstLastTime = 0.0;   // dt base for fling integration
static bool   s_lstRowArmed=false;   // long-press armed → 图层拖动就绪
// (#2973) 边缘渐进自动滚动活跃(鼠标悬停列表顶/底边缘区且列表可滚): 主循环
// 跳帧门(editorFrameNeeded)必须视为活跃帧, 否则鼠标静止悬停被edIdle跳帧,
// 泵只在0.5s醒帧跑一次(dt钳0.05s) → 自动滚动慢速爆发式前进=卡顿/异常
static bool   s_lstEdgeScroll=false;
// (#15094-4) 拖动指示线/槽位: 每帧由行循环采集(文档显示序 顶→底), 循环后绘制
static std::vector<int>   s_ldDisp;   // 本帧图层行栈索引(顶→底, 居中/断言用)
static std::vector<float> s_ldTop;    // 各行顶边屏幕Y(统一行: 图层行+页行)
static std::vector<float> s_ldBot;    // 各行底边屏幕Y(统一行)
// (#15099-2) 统一行: 图层行(kind0,ref=栈索引)与页行(kind1,ref=页id)混排,
// 指示线槽位跨页折算(拖到页行下半=入该页, 上半=页间)
static std::vector<int>   s_ldKind;
static std::vector<int>   s_ldRef;
static int   s_ldSlot=-1;             // 目标槽 = 指示线上方的行数(0=首前,n=尾后)
static float s_ldLineY=-1e9f;         // 指示线屏幕Y
static int   s_ldTo=-1;               // 槽位折算的 moveLayer 目标栈索引(-1=不动)
static int   s_ldPage=-1;             // (#15099-2/#15442 S6) 显式目标组键: 页工程=页id /
                                       // 动画模式=帧号(组行/邻层折算, -1=保持被拖层归宿)
static bool  s_ldGrpFrame=false;      // (#15442 S6) 目标组键=帧号(提交端改写frame字段)
static int   s_ldPgB=-1;              // (#15099-3) 页拖动目标边界(插入到该栈索引前, -1=末尾, -2=无)
// (#15094-6) 失焦自动居中首个选中图层: 待居中目标(栈索引, -1=无)
static int   s_centerSelIdx=-1;
static bool  s_panelWasFocused=false;
// (#2955) 页面分组展开状态(会话期): 展开的页集合, 默认空(全折叠);
// 当前显示页成为显示页时自动插入; 换文档复位(renderRightPanel 内检测)。
static std::set<int> s_pageExpanded;   // (#2974风主令#15170/#15171/#15172) 帧图层与页面图层同等处理:
                                       // 展开集页/帧共用(两模式互斥, grpKeyOf 组键不冲突);
                                       // 原独立 s_frameExpanded/s_lastAutoFrame 平行实现已删除
static int s_lastAutoPage=-2;          // (#15073) 上次显示组(页/帧), 检测切换→联动独显;
                                       // 文件级: 动画模式toggle在按钮区提前复位
// (#15076-4) Ctrl/Shift多页点击: 跳过一次切换独显(保持多页显示) —
// (#15106) 提升到文件级: 页行统一选择/收割路径(poll内)也要置位
static bool s_suppressAutoExclusive=false;

// tunables (mirror explorer.lua)
static constexpr float  kLstSlopPx   = 6.f;
static constexpr float  kLstVelWin   = 0.09f;  // velocity sample window (s)
static constexpr float  kLstFlingMin = 40.f;   // px/s, below = no fling
static constexpr float  kLstFlingRate= 2.6f;   // 1/s exp decay
static constexpr float  kLstFlingEps = 6.f;    // px/s, considered stopped
static constexpr float  kLstFlingMax = 9000.f;
static constexpr double kLstArmDelay = 0.30;   // long-press to arm layer drag
// (#15094-5) 边缘渐进自动滚动(explorer.lua 预览条 EDGE_ZONE_FRAC=0.15,
// 越靠近顶/底越快): 速度在 [min,max] 间线性爬坡
static constexpr float  kEdgeZoneFrac = 0.15f;
static constexpr float  kEdgeMinSpeed = 80.f;   // px/s @ zone 内侧起点(#15132 倍速)
static constexpr float  kEdgeMaxSpeed = 1800.f;  // px/s @ 列表顶/底边缘(#15132 倍速)
static constexpr ImU32  kDropIndCol   = IM_COL32(255,152,0,255); // 目标位置指示线(橙)

static void lstResetGesture(){
    s_lst=LayerListGesture{};
    s_lstRowArmed=false;
    s_lstFlingVel=0.f;
    s_lstEdgeScroll=false;
    s_ldSlot=-1; s_ldLineY=-1e9f; s_ldTo=-1; s_ldPage=-1; s_ldGrpFrame=false; s_ldPgB=-2;
}

// (#15140) 列表手势活跃导出(editorFrameNeeded 用): 按压/惯性滚动/拖动进行中
// (#2973) 加边缘渐进自动滚动悬停态: 否则鼠标静止时被跳帧, 自动滚动卡顿
bool editorGestureActive(){
    return s_lst.pressed || s_lstFlingVel!=0.f || s_ldSlot>=0 || s_lstRowArmed
           || s_lstEdgeScroll;
}

// (#15099-1) 懒加载未到页的锁定图标点击意图(会话级): 页id → 期望值;
// 该页层并入(或提取失败仅剩背景层)后收割应用到该页全部层, 换文档复位。
// (#15184) 组眼睛已改组级 groupHidden 即时生效(无需层到达收割), 仅锁定保留意图。
static std::map<int,int> s_pendingPgLock;

// (#2974风主令#15170/#15171) 组行统一抽象: 动画模式组键=帧号(frame≥0), 页面结构工程组键=
// 页号; "帧图层与页面图层同等处理" — 渲染/点击分发/选择/展开/独显共用同一代码路径,
// 仅组键来源不同。普通工程(无页无帧)不参与分组, 调用方以 grpMode 判定。
static int grpKeyOf(const EditorContext&ctx,const Layer& l){
    return ctx.groupKeyOf(l);   // (#15235) 单一口径: EditorContext::groupKeyOf
}

// (#15099-2/#2974风主令) 组归属/组段几何(页/帧共用 grpKeyOf): 组顶层/底层栈索引(-1=无层)
static int ldPageIdxOf(const EditorContext&ctx,int page,bool top){
    int r=-1;
    for(int i=0;i<(int)ctx.layers.size();i++){
        Layer*l=ctx.layers[i].get();
        if(!l)continue;
        if(grpKeyOf(ctx,*l)!=page)continue;
        if(r<0||(top?i>r:i<r))r=i;
    }
    return r;
}
static int ldLayerPageOf(const EditorContext&ctx,int idx){
    if(idx<0||idx>=(int)ctx.layers.size())return -1;
    Layer*l=ctx.layers[idx].get();
    return l?(l->page>=0?l->page:ctx.pdfEditPage):-1;
}
// (#15099-2/#15109/#2974) 边界口径(页/帧共用): 面板=组按栈索引升序首见排布(组内层行降序),
// 故某组行上/下方的落点=下方首个有层组的最低索引(插到该组之前); 下方无有层组 → 列表末尾
// (最高栈索引, 原始坐标 -1)。Orig=原始栈坐标(组块移动用), Erased=erase(from) 先执行折算。
static int ldBoundaryBelowOrig(const EditorContext&ctx,int fromRow){
    for(int k=fromRow+1;k<(int)s_ldKind.size();k++){
        if(s_ldKind[k]!=1&&s_ldKind[k]!=2)continue;   // 组行候选(页1/帧2)
        const int lo=ldPageIdxOf(ctx,s_ldRef[k],false);
        if(lo>=0)return lo;                // 该组最低索引=插入点(无层页行继续往下找)
    }
    return -1;                             // 列表末尾
}
static int ldBoundaryBelowErased(const EditorContext&ctx,int fromRow,int from){
    const int b=ldBoundaryBelowOrig(ctx,fromRow);
    if(b<0)return (int)ctx.layers.size()-1;   // 末尾: erase 后仍为最高索引
    return std::max(b-(from<b?1:0),0);
}
// (#15099-2/#15442 S6) 层的组键(栈索引→grpKeyOf, 越界/空=-1): 槽位折算的
// 邻层目标口径 — 页工程=页id, 动画模式=帧号, 与组行 ref 同一取值域。
static int ldLayerGrpOf(const EditorContext&ctx,int idx){
    if(idx<0||idx>=(int)ctx.layers.size())return -1;
    Layer*l=ctx.layers[idx].get();
    return l?grpKeyOf(ctx,*l):-1;
}
// (#15442 S6) 帧起始时刻(各帧时长前缀和): S2帧时钟=显示帧唯一来源
// (editorSvgAnimTick把svgAnimTime映射成animFrameCur, 暂停态也映射), 帧行
// 点击/入组切显示帧必须seek时钟到目标帧起始, 否则被tick映射回旧时钟帧。
static double ldFrameStartTime(const EditorContext&ctx,int frame){
    if(frame<=0)return 0;
    std::vector<float>dur=ctx.animFrameDurations();
    double acc=0;
    for(int i=0;i<frame&&i<(int)dur.size();i++)acc+=dur[i];
    return acc;
}
// (#15099-2/#15442 S6) 统一行槽位(指示线上方的行数) → moveLayer 目标栈索引 to +
// 显式目标组键 outGrp(页工程=页id / 动画模式=帧号; -1=保持被拖层归宿)。
// 统一行=图层行(kind0,ref=栈索引)+组行(页1/帧2,ref=组id)显示序混排(顶→底):
//  - 线上方邻行=图层行U → 被拖层落U之下, 目标组键=U组键(落点邻域; U公共层=-1保持)。
//  - 线上方邻行=组行P(线在P行下沿): P展开→入P作顶层内部层(to=P顶+1);
//    P折叠/无层→边界(该组段之下), 均显式入P(#15099: 拖到页面内部/页面之间;
//    #15442: 帧行同口径=拖入帧组, 归宿改写目标=帧号)。
//  - 首前(线在首行上方): 首行=组行(页/帧)→入该组顶; 首行=图层行→升到顶(旧公式)。
// erase(from) 先执行 → 参照索引按 from 相对位置前移1。
// outIsFrame: 目标组键为帧号(帧行折算/动画模式邻层) → 提交端改写 frame 字段。
static int ldSlotToTarget(const EditorContext&ctx,int slot,int from,int&outGrp,bool&outIsFrame){
    outGrp=-1;
    outIsFrame=false;
    const int n=(int)ctx.layers.size();
    const int m=(int)s_ldKind.size();
    if(m==0||from<0||from>=n)return -1;
    slot=std::clamp(slot,0,m);
    const int above=(slot>0)?slot-1:-1;
    if(above<0){                                   // 首前
        if(s_ldKind[0]==1||s_ldKind[0]==2){        // 首行=组行(页/帧) → 入该组顶
            const int P=s_ldRef[0];
            const int top=ldPageIdxOf(ctx,P,true);
            outGrp=P;
            outIsFrame=(s_ldKind[0]==2);
            if(top<0)return ldBoundaryBelowErased(ctx,0,from);
            return std::min(top+1-(from<=top?1:0),n-1);
        }
        const int u=s_ldRef[0];
        if(u==from)return -1;
        int to=u+1; if(from<u)to--;
        outGrp=ldLayerGrpOf(ctx,u);
        outIsFrame=ctx.animMode;
        return (to<0||to>=n)?-1:to;
    }
    if(s_ldKind[above]==0){                        // 线上方=图层行U → 落U之下
        const int u=s_ldRef[above];
        if(u==from)return -1;                      // 线紧贴自身 → no-op
        const int to=u-(from<u?1:0);
        outGrp=ldLayerGrpOf(ctx,u);
        outIsFrame=ctx.animMode;
        return (to<0||to>=n)?-1:to;
    }
    // 线上方=组行P: 线在P行下沿=P组顶 → 入P作顶层内部层(展开/折叠同口径, 与指示线
    // 位置一致; #15109 折叠分支原先插到组底且差1, 落点与线不符)
    const int P=s_ldRef[above];
    const int top=ldPageIdxOf(ctx,P,true);
    outGrp=P;
    outIsFrame=(s_ldKind[above]==2);
    if(top<0)                                        // 无层组: 该组的插入点(下方首个有层组之前)
        return ldBoundaryBelowErased(ctx,above,from);
    return std::min(top+1-(from<=top?1:0),n-1);
}

// (#15442 S6) 通用连续段块移动: 段[lo..hi]平移到边界b(原始栈坐标, 插到该索引前;
// -1=末尾)。活动层/多选随段重映射。no-op(边界落在段自身跨距内)/越界 → false。
// (自组段块移动提取: 组段与多选段共用同一平移+重映射核心)
static bool ldMoveSegment(EditorContext&ctx,int lo,int hi,int b){
    const int n=(int)ctx.layers.size();
    if(lo<0||hi<lo||hi>=n)return false;
    const int len=hi-lo+1;
    if(b>=lo&&b<=hi+1)return false;                // 自身边界/段内 → no-op
    const int pos=(b<0)?(n-len):(b>hi?b-len:b);    // 段最终起始索引
    if(pos<0||pos>n-len)return false;
    std::vector<std::unique_ptr<Layer>> seg;
    seg.reserve(len);
    for(int i=lo;i<=hi;i++)seg.push_back(std::move(ctx.layers[i]));
    ctx.layers.erase(ctx.layers.begin()+lo,ctx.layers.begin()+hi+1);
    ctx.layers.insert(ctx.layers.begin()+pos,
                      std::make_move_iterator(seg.begin()),
                      std::make_move_iterator(seg.end()));
    // 索引重映射: 活动层/多选随段平移(段内→pos起; 被越过区间反向平移)
    auto remap=[&](int i)->int{
        if(i>=lo&&i<=hi)return pos+(i-lo);
        if(pos<lo)return (i>=pos&&i<lo)?i+len:i;
        return (i>hi&&i<pos+len)?i-len:i;
    };
    ctx.activeLayerIdx=remap(ctx.activeLayerIdx);
    if(ctx.activeLayerIdx<0||ctx.activeLayerIdx>=n)ctx.activeLayerIdx=n-1;
    {
        std::set<int>ns;
        for(int i:ctx.multiSelectIndices){int r=remap(i);if(r>=0&&r<n)ns.insert(r);}
        ctx.multiSelectIndices=std::move(ns);
    }
    ctx.sanitizeSelection();
    return true;
}

// (#15099-3/#2974风主令) 整组块移动(页/帧共用): 组段[lo..hi]平移到边界b(原始栈坐标,
// 插到该索引前; -1=列表底)。活动层/多选随段重映射; renumber按模式连续化(页id改名/帧号)。
static bool ldMoveGroupSegment(EditorContext&ctx,int page,int b){
    std::vector<int> idxs;
    for(int i=0;i<(int)ctx.layers.size();i++){
        Layer*l=ctx.layers[i].get();
        if(!l)continue;
        if(grpKeyOf(ctx,*l)!=page)continue;
        idxs.push_back(i);
    }
    if(idxs.empty())return false;
    const int lo=idxs.front(),hi=idxs.back();
    if(hi-lo+1!=(int)idxs.size())return false;     // 组段不连续: 放弃(与 movePage 同口径)
    if(!ldMoveSegment(ctx,lo,hi,b))return false;
    if(ctx.animMode)ctx.renumberFrames();   // (#2974) 帧组段序连续化(页/帧同等)
    else ctx.renumberPages();
    ctx.markDirty();
    ctx.compositeDirty=true;
    ctx.markSceneDirtyFull();
    return true;
}

// (#15099-5/#15109) 区间下界: 锚点层所在页若整体已选中(锚点来自页行/整页/链条)→下界扩到
// 该页最低栈索引, 使连续选中覆盖锚点页全部图层(原以页顶为锚漏掉其下方层); 单行锚点保持原样。
// (#2974) 组化: 动画模式锚点组=帧(frame<0 背景层→保持单行锚)。
static int pgRangeLo(const EditorContext&ctx,int anchor){
    if(anchor<0||anchor>=(int)ctx.layers.size())return anchor;
    const Layer*al=ctx.layers[anchor].get();
    const int ap=al?grpKeyOf(ctx,*al):-1;
    if(ap<0)return anchor;
    int lo=anchor; bool allSel=true;
    for(int k=0;k<(int)ctx.layers.size();k++){
        const Layer*pl=ctx.layers[k].get();
        if(!pl)continue;
        if(grpKeyOf(ctx,*pl)!=ap)continue;
        if(k<lo)lo=k;
        if(!ctx.multiSelectIndices.count(k))allSel=false;
    }
    return allSel?lo:anchor;
}

// (#15109/#15099-3) 面板展示序页列表(唯一权威序): PDF=真实页 0..N-1 升序 + 插入页按锚点链
// 插到锚定真实页之前(锚=-1→末尾, 锚表缺失的有层插入页兜底追加末尾); 普通工程=栈序首见。
// 页行渲染与连续选中(range)必须共用此序 — 懒加载到达先后不得影响页序/连选范围。
static std::vector<int> ldDocPageOrder(const EditorContext&ctx){
    std::vector<int> pages;
    if(!ctx.hasPageStructure())return pages;
    std::set<int> seen;
    std::vector<int> stackSeen;
    for(auto&l:ctx.layers){
        if(!l)continue;
        int p=l->page>=0?l->page:ctx.pdfEditPage;
        if(p<0||seen.count(p))continue;
        seen.insert(p);
        stackSeen.push_back(p);
    }
    if(ctx.pdfSourcePages>0){
        std::map<int,std::vector<int>> insBefore;
        std::vector<int> insTail;
        for(auto&kv:ctx.insertedAnchors){
            if(kv.first<ctx.pdfSourcePages)continue;
            if(kv.second>=0&&kv.second<ctx.pdfSourcePages)insBefore[kv.second].push_back(kv.first);
            else insTail.push_back(kv.first);
        }
        for(int pg=0;pg<ctx.pdfSourcePages;pg++){
            auto it=insBefore.find(pg);
            if(it!=insBefore.end())for(int id:it->second)pages.push_back(id);
            pages.push_back(pg);
        }
        for(int id:insTail)pages.push_back(id);
        for(int p:stackSeen)
            if(p>=ctx.pdfSourcePages&&
               std::find(pages.begin(),pages.end(),p)==pages.end())pages.push_back(p);
    } else {
        pages=stackSeen;
    }
    return pages;
}

// (#15106-5) 组行统一选择语义(与图层行同款, 组行也是图层):
//   toggle=该组(页/帧)全部图层集合翻转(锚点兜底+active=组顶层, 同链条图标/Ctrl点击);
//   range =文档序上锚点组→目标组的**组集**连续选中(两端整组含入, 同 Shift/Ctrl+Shift/长按链条)。
// (#2974风主令) 帧图层与页面图层同等处理: 组键 grpKeyOf(动画模式=帧号, 页工程=页号);
// 懒加载提取仅页工程(帧组层恒在)。页层未提取→发起提取+pendingSelectPages 补递归全选。
static void groupSelectUnified(EditorContext&ctx,int pg,bool range){
    std::vector<int> pgIdxs;
    int top=-1; bool anyReal=false;
    for(int k=(int)ctx.layers.size()-1;k>=0;k--){
        Layer*pl=ctx.layers[k]?ctx.layers[k].get():nullptr;
        if(!pl)continue;
        if(grpKeyOf(ctx,*pl)!=pg)continue;
        pgIdxs.push_back(k);
        if(top<0)top=k;                     // 首见(最大索引)=该页顶层
        if(!pl->pageBgStratum)anyReal=true; // 派生背景层不算该页内容
    }
    if(!range){
        if(pgIdxs.empty()||!anyReal){
            // 未提取页: 发起提取+收割补选; 动画帧组无懒加载(层恒在)→空组直接返回
            if(!ctx.animMode){
                editorRequestPageLayers(ctx,pg);
                ctx.pendingSelectPages[pg]=false;   // 整页补选(exclusive由调用方决定)
                g_viewer.showToast(_("正在加载页面…"),g_config.toastDuration);
            }
            return;
        }
        s_suppressAutoExclusive=true;   // 保持既有可见页不被切页独显吞掉
        // (#3062 F1问题1) 锚点兜底仅当锚点不在目标组内: 单子图层帧组且锚点=该层时
        // 插入锚点→全组在集→allSel误判→erase清空(整组永远选不上); 锚点在组内
        // 不插, 空集→allSel=false→insert全组=正确选中。
        if(ctx.multiSelectIndices.empty()&&
           std::find(pgIdxs.begin(),pgIdxs.end(),ctx.activeLayerIdx)==pgIdxs.end())
            ctx.multiSelectIndices.insert(ctx.activeLayerIdx);
        bool allSel=!pgIdxs.empty();
        for(int i:pgIdxs)if(!ctx.multiSelectIndices.count(i)){allSel=false;break;}
        if(allSel){for(int i:pgIdxs)ctx.multiSelectIndices.erase(i);}
        else      {for(int i:pgIdxs)ctx.multiSelectIndices.insert(i);}
        ctx.activeLayerIdx=top;
        s_pageExpanded.insert(pg);
        return;
    }
    // ── range: 文档序页集(#15099-3"连选漏掉很多页面") ──
    // 原实现按**栈索引区间**[lo,hi]选中: 栈序=懒加载到达序≠文档序 → 区间跨错页;
    // 且只对目标页发提取请求, 区间内未加载的沿途页根本不在栈里 → 永远选不上(风主实测)。
    // 改为沿 ldDocPageOrder 逐页处理: 已加载页整页含入(锚点页按方向部分延伸),
    // 未加载页发起提取并登记 pendingSelectPages=false(到达后整页补选, 非独占)。
    const int anchor=ctx.activeLayerIdx>=0?ctx.activeLayerIdx:top;
    const Layer*al=(anchor>=0&&anchor<(int)ctx.layers.size())?ctx.layers[anchor].get():nullptr;
    const int apage=al?(al->page>=0?al->page:ctx.pdfEditPage):pg;
    const std::vector<int> order=ldDocPageOrder(ctx);
    int ia=-1,it=-1;
    for(int i=0;i<(int)order.size();i++){ if(order[i]==apage)ia=i; if(order[i]==pg)it=i; }
    if(ia<0||it<0){   // 兜底(页不在展示序): 退化为原栈区间两端整页含入 (动画帧组 order 恒空→恒走此栈区间路径, 帧段栈序连续)
        if(pgIdxs.empty()||!anyReal){
            if(!ctx.animMode){
                editorRequestPageLayers(ctx,pg);
                ctx.pendingSelectPages[pg]=true;
                g_viewer.showToast(_("正在加载页面…"),g_config.toastDuration);
            }
            return;
        }
        s_suppressAutoExclusive=true;
        // (#3062 F1问题1) 同toggle分支: 锚点在目标组内不插(区间含入锚点, 行为不变)
        if(ctx.multiSelectIndices.empty()&&
           std::find(pgIdxs.begin(),pgIdxs.end(),ctx.activeLayerIdx)==pgIdxs.end())
            ctx.multiSelectIndices.insert(ctx.activeLayerIdx);
        const int lo=std::min(pgRangeLo(ctx,anchor),pgIdxs.back());   // pgIdxs 降序采集
        const int hi=std::max(anchor,top);
        for(int k=lo;k<=hi;k++)ctx.multiSelectIndices.insert(k);
        s_pageExpanded.insert(pg);
        return;
    }
    s_suppressAutoExclusive=true;
    // (#3062 F1问题1) 同toggle分支: 锚点在目标组内不插(文档序路径整页含入锚点)
    if(ctx.multiSelectIndices.empty()&&
       std::find(pgIdxs.begin(),pgIdxs.end(),ctx.activeLayerIdx)==pgIdxs.end())
        ctx.multiSelectIndices.insert(ctx.activeLayerIdx);
    const bool down=it>ia;   // 目标页在锚点页之下(展示序向下) → 锚点页向下延伸
    bool requested=false;
    for(int i=std::min(ia,it);i<=std::max(ia,it);i++){
        const int p=order[i];
        std::vector<int> idxs; int t=-1; bool real=false;
        for(int k=(int)ctx.layers.size()-1;k>=0;k--){
            Layer*pl=ctx.layers[k]?ctx.layers[k].get():nullptr;
            if(!pl)continue;
            if((pl->page>=0?pl->page:ctx.pdfEditPage)!=p)continue;
            idxs.push_back(k);
            if(t<0)t=k;
            if(!pl->pageBgStratum)real=true;
        }
        if(idxs.empty()||!real){
            editorRequestPageLayers(ctx,p);
            ctx.pendingSelectPages[p]=false;   // 到达后整页补选(保持多选, 不清集)
            s_pageExpanded.insert(p);
            requested=true;
            continue;
        }
        if(p==apage&&p!=pg){
            bool allSel=true;
            for(int k:idxs)if(!ctx.multiSelectIndices.count(k)){allSel=false;break;}
            if(allSel){for(int k:idxs)ctx.multiSelectIndices.insert(k);}
            else if(down){ for(int k=0;k<=anchor;k++){ Layer*pl=ctx.layers[k]?ctx.layers[k].get():nullptr;
                if(pl&&grpKeyOf(ctx,*pl)==p)ctx.multiSelectIndices.insert(k);} }
            else { for(int k=anchor;k<(int)ctx.layers.size();k++){ Layer*pl=ctx.layers[k]?ctx.layers[k].get():nullptr;
                if(pl&&grpKeyOf(ctx,*pl)==p)ctx.multiSelectIndices.insert(k);} }
        } else {
            for(int k:idxs)ctx.multiSelectIndices.insert(k);   // 目标页/中间页整页含入
        }
    }
    if(requested)g_viewer.showToast(_("正在加载页面…"),g_config.toastDuration);
    s_pageExpanded.insert(pg);
}

// (#15106-1) 可见的非显示页若缺背景层 → 按需补发惰性背景渲染请求:
// 懒提取页的对象层"未编辑不渲染"(背景已含原内容), 无背景层=页内容不可见;
// 显示页由 pollPageBackground 自动负责, 非显示页须显式请求(单飞串行, 失败不重试)。
static void ldEnsureVisiblePageBg(EditorContext&ctx){
    if(!ctx.hasPageStructure())return;
    for(auto&l:ctx.layers){
        if(!l||!l->visible)continue;
        const int p=l->page>=0?l->page:ctx.pdfEditPage;
        // (#15184) 组隐藏的层不参与显示(组级口径) → 无需补背景
        if(p<0||!groupOnDisplay(ctx,l.get())||layerOnDisplayPage(ctx,l.get()))continue;
        if(p==ctx.pageBgReqPage||ctx.pageBgFailed.count(p))continue;
        bool hasBg=false;
        for(auto&m:ctx.layers){
            if(!m||!m->pageBgStratum)continue;
            if((m->page>=0?m->page:ctx.pdfEditPage)!=p)continue;
            hasBg=true;break;
        }
        if(!hasBg){editorRequestPageBackground(ctx,p);break;}   // 单发/帧(单飞串行)
    }
}


// Per-frame gesture pump. Runs once per list render, BEFORE the row loop.
// (#15094) 短按竖向位移=滚动跟手+惯性; 长按 armed 后再位移=图层拖动(dragMode)。
static void lstGesturePump(ImGuiWindow* win, double now){
    ImGuiIO& io=ImGui::GetIO();
    const bool scrollable = win && win->ScrollMax.y > 0.5f;
    s_lstEdgeScroll=false;   // (#2973) 每渲染帧复位, 边缘滚动块内按需置位

    // ── release ──
    if(s_lst.pressed && !io.MouseDown[0]){
        s_lst.pressed=false;
        if(s_lst.dragMode){
            // (#15094-4) 图层拖动收尾: 用上一帧算出的目标槽提交移动
            // (#2961) 不置 suppressClick: 拖动置位时 clickRow 已复位 -1,
            // 分发块(clickRow>=0/-2)自然跳过; 置了反而永久残留 → 吞掉下次
            // 正常点击(K3拖动后首次点击必吞, 实测 1/2 概率复现)。
            s_lst.dragCommit=true;
        } else if(s_lst.pgDrag){
            // (#15099-3) 整页拖动收尾: 用上一帧算出的页组边界提交块移动
            // (#2961) 同上: clickRow 已复位, 无需也无害残留 suppressClick。
            s_lst.pgCommit=true;
        } else if(s_lst.active){
            s_lst.suppressClick=true;  // eat the deferred click
            // velocity over trailing window (stiction: paused >window = no fling)
            // finger down (y↑) → content follows down → Scroll.y decreases → v<0
            float v=0.f;
            if(!s_lst.hist.empty() && now-s_lst.hist.back().t<=kLstVelWin
               && s_lst.hist.size()>=2){
                auto&h=s_lst.hist; size_t n=h.size();
                if(h[n-1].t-h[0].t>0.008)
                    v=-(h[n-1].y-h[0].y)/float(h[n-1].t-h[0].t);
            }
            s_lstFlingVel=std::clamp(v,-kLstFlingMax,kLstFlingMax);
            if(fabsf(s_lstFlingVel)<kLstFlingMin)s_lstFlingVel=0.f;
        }
        s_lst.active=false;
        s_lst.dragMode=false;
        s_lst.pgDrag=false;
        s_lst.hist.clear();
        s_lstRowArmed=false;
    }

    if(s_lst.pressed){
        float dx=io.MousePos.x-s_lst.pressX;
        float dy=io.MousePos.y-s_lst.pressY;
        if(!s_lst.dragMode&&!s_lst.pgDrag){
            if(s_lstRowArmed && s_lst.clickKind==0 && s_lst.dragFrom>=0 &&
               (fabsf(dx)>kLstSlopPx || fabsf(dy)>kLstSlopPx)){
                // (#15094-4) 长按 armed 后再位移 → 图层拖动(吞掉点击, 无惯性)
                s_lst.dragMode=true;
                s_lst.active=false;
                s_lst.hist.clear();
                s_lst.clickRow=-1;
                s_lstFlingVel=0.f;
            } else if(s_lstRowArmed && s_lst.clickKind==0 && s_lst.dragPg>=0 &&
                      (fabsf(dx)>kLstSlopPx || fabsf(dy)>kLstSlopPx)){
                // (#15099-3) 长按页行主体 armed 后再位移 → 整页拖动(块移动)
                s_lst.pgDrag=true;
                s_lst.active=false;
                s_lst.hist.clear();
                s_lst.clickRow=-1;
                s_lstFlingVel=0.f;
            } else if(!s_lst.active && !s_lstRowArmed && fabsf(dy)>kLstSlopPx && fabsf(dy)>=fabsf(dx)){
                // (#15094-3) 短按竖向位移 → 滚动跟手手势(列表可滚动时; 基准只在起始帧定一次)
                if(scrollable){
                    s_lst.active=true;
                    s_lst.hist.clear();
                    s_lst.pressX=io.MousePos.x; s_lst.pressY=io.MousePos.y;
                    s_lst.pressScroll=win->Scroll.y;
                }
            } else if(!s_lst.active && !s_lstRowArmed
                      && fabsf(dx)<=kLstSlopPx && fabsf(dy)<=kLstSlopPx
                      && now-s_lst.pressT>=kLstArmDelay){
                s_lstRowArmed=true; // long-press armed → 图层拖动就绪
            }
        }
        // ── gesture follow: content sticks to finger ──
        if(s_lst.active && scrollable){
            float target=s_lst.pressScroll-(io.MousePos.y-s_lst.pressY);
            target=std::clamp(target,0.f,win->ScrollMax.y);
            ImGui::SetScrollY(win,target);
            s_panelDbg.followCnt++;      // 诊断: 分支执行次数/目标值
            s_panelDbg.lastTarget=target;
            s_lst.hist.push_back({io.MousePos.y,now});
            while(s_lst.hist.size()>2 && now-s_lst.hist.front().t>kLstVelWin)
                s_lst.hist.erase(s_lst.hist.begin());
        }
    }

    const double dt=s_lstLastTime>0.0?std::min(0.05,now-s_lstLastTime):0.016;

    // ── fling integration (frame-rate independent) ──
    if(!s_lst.pressed && s_lstFlingVel!=0.f && win){
        float target=win->Scroll.y+s_lstFlingVel*(float)dt;
        if(target<=0.f){target=0.f;s_lstFlingVel=0.f;}          // hard stop
        else if(target>=win->ScrollMax.y){target=win->ScrollMax.y;s_lstFlingVel=0.f;}
        else s_lstFlingVel*=expf(-kLstFlingRate*(float)dt);
        if(fabsf(s_lstFlingVel)<kLstFlingEps)s_lstFlingVel=0.f;
        ImGui::SetScrollY(win,target);
    }

    // ── (#15094-5) 边缘渐进自动滚动(explorer.lua 预览条同款): 鼠标靠近列表
    //    顶/底自动滚动, 越近越快; 跟手滚动手势优先(手指赢), 弹窗打开时不滚 ──
    if(win && scrollable && !s_lst.active &&
       !ImGui::IsPopupOpen((ImGuiID)0,ImGuiPopupFlags_AnyPopup)){
        const ImVec2& mp=io.MousePos;
        if(mp.x>=win->Pos.x&&mp.x<=win->Pos.x+win->Size.x&&
           mp.y>=win->Pos.y&&mp.y<=win->Pos.y+win->Size.y){
            const float zone=std::max(uiPx(24.f),win->Size.y*kEdgeZoneFrac);
            const float my=mp.y-win->Pos.y;
            float v=0.f;
            if(my<zone){
                const float r=1.f-my/zone;
                v=-(kEdgeMinSpeed+(kEdgeMaxSpeed-kEdgeMinSpeed)*r);
            } else if(my>win->Size.y-zone){
                const float r=(my-(win->Size.y-zone))/zone;
                v=kEdgeMinSpeed+(kEdgeMaxSpeed-kEdgeMinSpeed)*r;
            }
            if(v!=0.f){
                const float ty=std::clamp(win->Scroll.y+v*(float)dt,
                                          0.f,win->ScrollMax.y);
                // (#2973) 实际有位移才算活跃帧(滚到端点悬停不再拉起帧率)
                s_lstEdgeScroll=(ty!=win->Scroll.y);
                ImGui::SetScrollY(win,ty);
            }
        }
    }

    s_lstLastTime=now;
    if(io.MouseWheel!=0.f)s_lstFlingVel=0.f; // wheel kills fling
}

// 复制当前选中的所有图层(无选中时复制活动层)
// 降序逐个复制使插入不偏移待处理索引, 副本位于各原图层上方并选中新副本
// (#2745) 返回false=无任何有效目标(调用方弹toast, 不再"静默无反应")
static bool duplicateSelectedLayers(EditorContext&ctx){
    // 自愈: 剔除陈旧/越界多选索引, 并让activeLayerIdx与集合一致(UI所见==实际选中)
    ctx.sanitizeSelection();
    if(ctx.layers.empty())return false;
    std::vector<int> idxs=ctx.getSelectedIndices();
    if(idxs.empty()){
        // ④点击无反应兜底: 选中集空且activeLayerIdx无效 → 兜底选中最底层(0号)并提示
        if(ctx.activeLayerIdx>=0&&ctx.activeLayerIdx<(int)ctx.layers.size())
            idxs.push_back(ctx.activeLayerIdx);
        else{
            ctx.multiSelectIndices.clear();
            ctx.activeLayerIdx=0;
            idxs.push_back(0);
            g_viewer.showToast(_("未选中图层, 已选中0号图层并复制"));
        }
    }
    if(idxs.empty())return false;
    std::sort(idxs.begin(),idxs.end(),std::greater<int>());
    for(int i:idxs) ctx.duplicateLayer(i);
    // 选中新副本: 原索引升序ok的副本位于ok+k+1
    ctx.multiSelectIndices.clear();
    std::sort(idxs.begin(),idxs.end());
    for(size_t k=0;k<idxs.size();k++) ctx.multiSelectIndices.insert(idxs[k]+(int)k+1);
    if(!idxs.empty()) ctx.activeLayerIdx=idxs.back()+(int)idxs.size();
    ctx.sanitizeSelection();
    return true;
}

// (#2755/#13496,#13497) 「合并图层」统一入口(顶部图标按钮 + 图层右键菜单共用):
// 同类(像素/蒙版/线框正选/线框反选)各合成一层, 选中集映射到结果层.
// (#14709风主令) 只选中一个图层且下一层(紧邻下方)是同类图层 → 向下合并一次
// (复用mergeDown: 锁定拒绝/GPU合成/曲线锚点并集/选中多选fixup全同款,
// 成功判定=层数-1; 同类口径=mergeSelectedLayers的groupOf六类互不跨)。
// 无同类可合并 → toast提示不入历史(#2745原则: 不"静默无反应")
static void mergeSelectedLayersUI(EditorContext&ctx){
    editorFlushPendingStrokeReadbacks(); // 合成取像素, 在飞笔迹先落地
    std::vector<int> sel=ctx.getSelectedIndices(); // 单选(无多选)=活动层
    if(sel.size()==1){
        const int idx=sel[0];
        Layer*top=(idx>=0&&idx<(int)ctx.layers.size())?ctx.layers[idx].get():nullptr;
        Layer*bot=(idx>0&&idx<(int)ctx.layers.size())?ctx.layers[idx-1].get():nullptr;
        if(top&&bot){
            bool sameGroup;
            if(top->isCurveLayer&&bot->isCurveLayer)
                sameGroup=(top->inverted==bot->inverted)&&
                          (top->isVectorLayer==bot->isVectorLayer);
            else
                sameGroup=(!top->isCurveLayer&&!bot->isCurveLayer)&&
                          (top->isMaskLayer==bot->isMaskLayer);
            if(sameGroup){
                const size_t before=ctx.layers.size();
                ctx.mergeDown(idx);        // 紧邻同类→合并目标必为idx-1
                if(ctx.layers.size()==before-1){   // 合并成功(层-1)
                    syncOverlayFromCurveLayers(); // 线框层变化后overlay与图层一致重建
                    pushHistorySnapshot();
                    return;
                }
                // 失败(锁定/GPU合成失败): 继续走多选路径(单选必toast提示)
            }
        }
    }
    if(ctx.mergeSelectedLayers()){
        syncOverlayFromCurveLayers();    // 线框层重排后overlay曲线与图层一致重建
        pushHistorySnapshot();
    } else {
        // (#2944 规则5) 跨页选中集拒绝合并 → 专门提示(区分"无同类可合并")
        bool crossPage=false;
        if(ctx.pageMode()){
            int p0=-1;
            for(int i:ctx.getSelectedIndices()){
                Layer*l=(i>=0&&i<(int)ctx.layers.size())?ctx.layers[i].get():nullptr;
                if(!l)continue;
                int p=l->page>=0?l->page:ctx.pdfEditPage;
                if(p0<0)p0=p;
                else if(p!=p0){crossPage=true;break;}
            }
        }
        g_viewer.showToast(crossPage?_("选中图层跨页面，请按页分别合并")
                                    :_("选中的图层不足或无同类可合并"));
    }
}

// ── (#2791/#13681) 图层行内改名: 右键菜单「图层改名」+ F2热键共用 ──
// 图层面板目标行的名字文本直接变输入框(Enter/失焦=确定, Esc=取消);
// 重名自动追加数字后缀(ensureUniqueName, 严格禁重名); 空名/纯空白拒绝
static int  s_renameLayerIdx = -1;        // 行内编辑中的图层索引(-1=无会话)
static bool s_renameJustStarted = false;  // 会话首帧(自动聚焦+全选)
static char s_renameBuf[256] = "";

// 开始行内改名: layerIdx=-1 → 当前活动层; 目标无效则忽略
void editorBeginLayerRename(int layerIdx){
    auto& ctx = editorCtx();
    if (layerIdx < 0) layerIdx = ctx.activeLayerIdx;
    if (layerIdx < 0 || layerIdx >= (int)ctx.layers.size() || !ctx.layers[layerIdx])
        return;
    strncpy_s(s_renameBuf, sizeof(s_renameBuf), ctx.layers[layerIdx]->name.c_str(), _TRUNCATE);
    s_renameLayerIdx = layerIdx;
    s_renameJustStarted = true;
}

// 行内改名输入框提交(确定): trim首尾空白, 空名=放弃修改; 重名自动数字后缀
static void layerRenameCommit(EditorContext& ctx, Layer* l, int idx){
    std::string nm = s_renameBuf;
    size_t b = 0, e = nm.size();
    while (b < e && (nm[b] == ' ' || nm[b] == '\t')) b++;
    while (e > b && (nm[e-1] == ' ' || nm[e-1] == '\t')) e--;
    nm = nm.substr(b, e - b);
    if (!nm.empty()) {
        std::string fin = ctx.ensureUniqueName(nm, idx);
        if (fin != l->name) {
            l->name = std::move(fin);
            ctx.markDirty();
            pushHistorySnapshot();
        }
    }
}

// (#2755/#13498) 图层移动可行性(与右键菜单上移/下移同一判定): 两端都不是锁定层才可移动
static bool layerMoveOK(EditorContext&ctx,int idx,int to){
    if(idx<0||idx>=(int)ctx.layers.size()||to<0||to>=(int)ctx.layers.size()||idx==to)return false;
    Layer*l=ctx.layers[idx].get(),*t=ctx.layers[to].get();
    return l&&t&&!l->locked&&!t->locked;
}

// (#2755/#13498) 上移/下移顶部按钮入口: 不可移动则toast提示(不静默无反应)
// (#2944 规则2) Ctrl按住=跨页重组(归宿=目标图层页, 不产生新页)
static void moveLayerUI(EditorContext&ctx,int idx,int to){
    if(layerMoveOK(ctx,idx,to)){
        ctx.moveLayer(idx,to,ImGui::GetIO().KeyCtrl); pushHistorySnapshot();
    }
    else g_viewer.showToast(_("该图层无法移动位置"));
}

// (#2757/#13502,#13505) 图层可见性批量操作(右键菜单 + RPC editor.layer.hide_others/show_all 共用):
// editorHideOtherLayers=隐藏未选中图层(已选中层的可见性不动); editorShowAllLayers=全部设为可见。
// 与行眼睛按钮同语义: 只markDirty不入历史(可见性是叠加显示属性, undo经既有快照恢复);
// visible变化影响线框层参与集 → syncOverlayFromCurveLayers重建蒙版/选区。
// 返回true=有图层状态改变; 菜单以同判据置灰, 不静默无反应。
static std::set<int> ctxSelectedSet(const EditorContext&ctx){
    std::set<int> s;
    for(int i:ctx.getSelectedIndices())s.insert(i);
    return s;
}
static bool hideOthersAvailable(const EditorContext&ctx){
    auto sel=ctxSelectedSet(ctx);
    for(int i=0;i<(int)ctx.layers.size();i++){
        const Layer*l=ctx.layers[i].get();
        if(l&&l->visible&&!sel.count(i))return true;
    }
    return false;
}
static bool showAllAvailable(const EditorContext&ctx){
    for(auto&l:ctx.layers) if(l&&!l->visible) return true;
    return false;
}
bool editorHideOtherLayers(){
    auto&ctx=editorCtx();
    auto sel=ctxSelectedSet(ctx);
    bool changed=false;
    for(int i=0;i<(int)ctx.layers.size();i++){
        if(sel.count(i))continue; // 选中层可见性保持不变(#13505风主令)
        Layer*l=ctx.layers[i].get();
        if(l&&l->visible){ l->visible=false; changed=true; }
    }
    if(changed){ ctx.markDirty(); syncOverlayFromCurveLayers(); g_viewer.needsUpdate=true; }
    return changed;
}
bool editorShowAllLayers(){
    auto&ctx=editorCtx();
    bool changed=false;
    for(auto&l:ctx.layers){
        if(l&&!l->visible){ l->visible=true; changed=true; }
    }
    if(changed){ ctx.markDirty(); syncOverlayFromCurveLayers(); g_viewer.needsUpdate=true; }
    return changed;
}

// (#2757/#13503) 图层名显示串: 最多 kLayerNameMaxChars 个 UTF-8 码点, 超长截断补省略号…
// 完整名仍保留(持久化/行内改名输入框可见, #15194 起无行 tooltip);
// 面板宽度按此截断串的实际文字宽计算。
static const size_t kLayerNameMaxChars=12;
static std::string layerNameDisplay(const std::string& name){
    size_t chars=0,i=0;
    while(i<name.size()){
        if(chars>=kLayerNameMaxChars)break;
        uint8_t b=(uint8_t)name[i];
        size_t step=(b<0x80)?1:(b>=0xF0)?4:(b>=0xE0)?3:(b>=0xC0)?2:1;
        i+=step; ++chars;
    }
    if(i>=name.size())return name;
    return name.substr(0,i)+"\xE2\x80\xA6"; // "…"
}

// (#2989/#15200) 名区按可用宽二次截断: 逐 UTF-8 码点累量文字宽, 放不下则截断补
// 省略号… — 保证图层名永不覆盖行右端链接(多选)图标(缩进子层/页前缀挤占时自适应)。
static std::string layerNameFitWidth(const std::string& s, float maxW){
    if(maxW<=0.f) return std::string();
    if(ImGui::CalcTextSize(s.c_str()).x<=maxW) return s;
    static const std::string ell="\xE2\x80\xA6"; // "…"
    const float ellW=ImGui::CalcTextSize(ell.c_str()).x;
    size_t i=0,cut=0;
    while(i<s.size()){
        uint8_t b=(uint8_t)s[i];
        size_t step=(b<0x80)?1:(b>=0xF0)?4:(b>=0xE0)?3:(b>=0xC0)?2:1;
        if(ImGui::CalcTextSize(s.substr(0,i+step).c_str()).x+ellW>maxW)break;
        i+=step; cut=i;
    }
    return s.substr(0,cut)+ell;   // cut=0(极窄)=仅省略号
}


// (#3320 refine3项19) renderRightPanel按面板UI域拆分 — 纯搬运, 行为零变更

// 顶部按钮行域: 新建/复制/合并/上移/下移/动画模式/删除图层
static void renderRightTopOps(EditorContext& ctx, float bw){
    ImGui::PushID("topOps"); // bw(按钮尺寸)与面板宽度下限统一由上方计算决定(#13501)
    // (#3178) 自动化快照: 首按钮左上/尺寸 — 动画模式等按钮的ui_click定位
    s_panelDbg.topOpsX=ImGui::GetCursorScreenPos().x;
    s_panelDbg.topOpsY=ImGui::GetCursorScreenPos().y;
    s_panelDbg.topOpsBW=bw;
    ImGui::BeginDisabled(editorReadOnlyActive());   // (#3038) 只读模式: 图层结构操作禁用
    // 新建图层(#2755/#13499): 在第一个(最上层)选中图层上方新建全透明像素图层, 自动命名"图层<id>"禁止同名
    // (#16087风主令) hover提示随模式说明Ctrl语义: 动画帧/页面分组
    const char* addLayerTip = ctx.animMode ? _("新建图层，+Ctrl新建动画帧")
                              : (ctx.hasPageStructure() ? _("新建图层，+Ctrl新建页面")
                                                          : _("新建图层"));
    if(iconBtn(EDI_AddLayer,addLayerTip,bw)){
        int anchor = ctx.activeLayerIdx; // 无选中时插到活动层上方
        for (int i : ctx.getSelectedIndices()) anchor = std::max(anchor, i);
        if (anchor < 0 || anchor >= (int)ctx.layers.size()) anchor = (int)ctx.layers.size() - 1;
        // (#14960 规则3/4) Ctrl+新建: 页归属文档在「选中第一个页面」上方插入新页
        // (新层归宿该新页); (#15073) 普通文档=启用/扩展页面分层(现有层归第1页,
        // 新层归新页); 无 Ctrl=归宿当前选中页(规则3, addLayerAt 内统一处理)
        // (#2974风主令#15172) 动画模式同等语义: Ctrl+新建=在「选中第一个帧组」上方
        // 插入新帧图层组(新层归宿该新帧), 数据结构与页面分层同构
        if ((ImGui::GetIO().KeyMods & ImGuiMod_Ctrl) != 0) {
            // (#16088风主令) 动画模式优先(页面结构并存时组键=frame): Ctrl新建=新帧组
            if (ctx.animMode)
                ctx.addLayerOnNewFrame(ctx.uniqueLayerName(_("图层")));
            else
                ctx.addLayerOnNewPage(ctx.uniqueLayerName(_("图层")));
        } else {
            ctx.addLayerAt(anchor + 1, ctx.uniqueLayerName(_("图层")));
        }
        pushHistorySnapshot();
    }
    ImGui::SameLine(0,2);
    // 复制图层: 选中多个图层时逐个复制, 副本位于各原图层上方
    if(iconBtn(EDI_Duplicate,_("复制图层"),bw)){
        editorFlushPendingStrokeReadbacks(); // 复制用CPU像素, 在飞笔迹先落地
        if(duplicateSelectedLayers(ctx)) pushHistorySnapshot();
    }
    ImGui::SameLine(0,2);
    // 合并图层(#13497): 同类合并所有选中图层, 与右键菜单「合并图层」同功能
    if(iconBtn(EDI_MergeLayers,_("合并图层"),bw)) mergeSelectedLayersUI(ctx);
    ImGui::SameLine(0,2);
    // 上移/下移(#13498): 活动层位置上移/下移, 与右键菜单同语义(锁定层不可移动)
    // (#15080-2/#2974风主令) 分组工程(页面结构/动画模式)同等处理: 整组块移动
    // (页段交换=movePage, 帧段交换=moveFrame); 普通工程: 单层移动(原语义)
    if(iconBtn(EDI_LayerUp,_("上移"),bw)){
        const Layer*al=ctx.activeLayer();
        const int ap=al?grpKeyOf(ctx,*al):-1;
        if(ctx.animMode&&ap>=0){
            if(!ctx.moveFrame(ap,true))g_viewer.showToast(_("帧已在最上层"));
        } else if(ctx.hasPageStructure()&&ap>=0){
            if(!ctx.movePage(ap,true))g_viewer.showToast(_("页面已在最上层"));
        } else moveLayerUI(ctx,ctx.activeLayerIdx,ctx.activeLayerIdx+1);
    }
    ImGui::SameLine(0,2);
    if(iconBtn(EDI_LayerDown,_("下移"),bw)){
        const Layer*al=ctx.activeLayer();
        const int ap=al?grpKeyOf(ctx,*al):-1;
        if(ctx.animMode&&ap>=0){
            if(!ctx.moveFrame(ap,false))g_viewer.showToast(_("帧已在最下层"));
        } else if(ctx.hasPageStructure()&&ap>=0){
            if(!ctx.movePage(ap,false))g_viewer.showToast(_("页面已在最下层"));
        } else moveLayerUI(ctx,ctx.activeLayerIdx,ctx.activeLayerIdx-1);
    }
    ImGui::SameLine(0,2);
    // 动画模式开关: 开启后图层可标记为动画帧(帧时长/插值), 保存时写入fcp动画属性
    // (#2974风主令#15172) 帧图层⇔页面图层=同一结构的改名: 切换仅同步组归宿字段
    // (frame=page / page=frame), 栈序与分组划分不变 — 面板/独显按新模式解释同一分组。
    if(iconBtn(EDI_AnimMode,_("动画模式"),bw,ctx.animMode,0,true)){
        ctx.animMode=!ctx.animMode;
        if(ctx.animMode){
            if(!ctx.hasPageStructure()){
                // (#3178风主令) 无组工程开启动画: 以普通图像层为分隔自动建
                // 帧组+每组新建空帧父图层(页面工程保持下方page→frame改名语义)
                ctx.buildFramesFromPixelLayers();
            } else {
            // (#15172/#15159-3) 页→帧改名: 组归属镜像(page=权威; 无页归属=
            // 公共背景层, 分组结构不变)。帧归属与动画标记独立(标记=渲染开关)。
            for(auto&l:ctx.layers) if(l) l->frame=(l->page>=0?l->page:-1);
            ctx.renumberFrames();
            if(ctx.animFrameCur<0&&ctx.animFrameCount()>0)ctx.animFrameCur=0;
            // (#2974风主令#15159-3) 页→帧改名: 缩略图纹理随组键迁移(画面保留)
            for(auto&kv:ctx.pageThumbs){
                auto&t=ctx.frameThumbs[kv.first];
                if(!t.tex){t.tex=kv.second.tex;t.w=kv.second.w;t.h=kv.second.h;}
                else if(kv.second.tex&&render::g_backend)
                    render::g_backend->destroyTexture(kv.second.tex);
            }
            ctx.pageThumbs.clear();
            }
        } else {
            // 帧→页改名: 组归属镜像(frame=权威)
            for(auto&l:ctx.layers) if(l) l->page=(l->frame>=0?l->frame:-1);
            for(auto&kv:ctx.frameThumbs){
                auto&t=ctx.pageThumbs[kv.first];
                if(!t.tex){t.tex=kv.second.tex;t.w=kv.second.w;t.h=kv.second.h;}
                else if(kv.second.tex&&render::g_backend)
                    render::g_backend->destroyTexture(kv.second.tex);
            }
            ctx.frameThumbs.clear();
        }
        s_lastAutoPage=-2;   // 强制联动独显重算(新组头=当前组, 显示不变)
        ctx.groupHidden.clear();   // (#15184) 组键空间互斥(帧号/页号), 切换重置组级显示
        ctx.markDirty();
    }
    ImGui::SameLine(0,2);
    // 删除图层(#2755/#13502): 按钮恒显示(不再因层数/锁定条件消失导致行宽抖动),
    //   不可删除时toast说明原因(#2745原则: 不"静默无反应")
    Layer* delL=ctx.activeLayer();
    if(iconBtn(EDI_Delete,_("删除图层"),bw)){
        if(!delL){
            g_viewer.showToast(_("未选中图层, 无法删除"));
        } else if(ctx.layers.size()<=1){
            g_viewer.showToast(_("只有一个图层, 无法删除"));
        } else {
            // (#14072-3风主令) 删除所有选中图层(未多选时=活动层);
            // 锁定/调色范围链接的图层逐个跳过并按原因toast(#2745不静默)
            bool anyCurve=false;
            for(int si: ctx.getSelectedIndices())
                if(si>=0&&si<(int)ctx.layers.size()&&ctx.layers[si]&&
                   ctx.layers[si]->isCurveLayer) anyCurve=true;
            if(anyCurve){
                // curve图层删除: 清除overlay悬停/拖拽的活动曲线引用(图层即将
                // 消失) + 重建选区(mask来源图层消失)。
                // (#2897风主令) 严禁置空activeCurveOverride: override=nullptr后
                // currentCurves()=imageCurves(看图模式数据), 编辑器内后续曲线
                // 操作/对账会把编辑器线框直接写进看图模式并随save()持久化
                // sidecar("退出编辑器后看图模式多出线框"根因)。清引用用
                // resetInteraction(下方syncOverlayFromCurveLayers同样内含)。
                g_overlay.resetInteraction();
                ctx.selection.clear();
                s_curveMaskDirty=true;
            }
            // (#2678) 笔画回读冲刷: deleteLayer释放层纹理会作废在飞回读buffer
            editorFlushPendingStrokeReadbacks();
            std::vector<std::string> refLock, refLink;
            int del=ctx.deleteSelectedLayers(&refLock,&refLink);
            if(del>0){
                pushHistorySnapshot();   // 需求#2734-11: 结构变化入历史
                // (#14072-4风主令) 删除当帧即清除渲染: overlay重建+场景全量
                // 重画+强制刷新(此前矢量线框残留要等鼠标移动才消失)
                syncOverlayFromCurveLayers();
                ctx.markSceneDirtyFull();
                g_viewer.needsUpdate=true;
                dbgPrint("[editor#2278] 删除图层%d个\n",del);
            }
            if(!refLock.empty()){
                g_viewer.showToast(_("该图层已锁定，无法删除"));
            } else if(!refLink.empty()){
                char tmsg[256];
                snprintf(tmsg,sizeof tmsg,_("已关联图层%s，无法删除"),refLink[0].c_str());
                // (#2893) 图层名动态 → 稳定身份键
                g_viewer.showToast(tmsg, g_config.toastDuration,
                                   kToastColDefault, "已关联图层，无法删除");
            } else if(del==0){
                g_viewer.showToast(_("只有一个图层, 无法删除"));
            }
        }
    }
    // (#2755/#13502 旧补丁已删除, #3070 F7): 这里曾插 Dummy(按钮行总宽) 撑宽内容,
    // 用于对抗 AlwaysAutoResize 宽度反馈不可靠(删除按钮被 ItemAdd 裁掉)。面板宽度
    // 自 #15094-1 起由 pw 显式给定(上方 kTopBtns*bw+… 下限), Dummy 失去作用且会白占
    // 一行间距 → 移除; 按钮行完整性改由 pw 下限保证(单一宽度权威)。
    ImGui::EndDisabled();   // (#3038) 只读门控(topOps)
    ImGui::PopID();
}

static void renderRightPanel(){
    auto&ctx=editorCtx();
    // (#2745) 图层面板每帧渲染前自愈选中状态: 剔除越界索引/以集合为准校准activeLayerIdx
    // → 保证面板高亮(isLayerSelected)==实际选中集(getSelectedIndices),
    // 任何未同步的结构变更路径(自动建层/删层/重排/导入)都在此被兜住。
    ctx.sanitizeSelection();
    // 行尺寸(自适应字号): 提前定出, 供面板宽度计算与行渲染共用同一口径(#13503)
    float thumbSize=uiPx(36);      // 图层缩略图
    float statusBtnSize=uiPx(24);  // 行内状态按钮(可见性/锁定/动画帧/链接)统一尺寸
    float pw=uiPx(200); // 宽度自适应字号: 基准200px × uiPanelScale
    // (#2755/#13501,#13502) 顶部按钮行所需宽度纳入面板宽度下限: iconBtn是手动ItemSize
    //   (无FramePadding), 行宽=n*bw+(n-1)*gap; AlwaysAutoResize对可滚动列表的宽度反馈
    //   不可靠(按钮增多/长语言名时被裁掉) → 显式下限+安全余量保证按钮行完整显示。
    //   余量必须>0: 恰好等于内容宽时最后一个按钮(ItemAdd边界)会被裁掉(#13502实测删除按钮消失)。
    const float bw=uiPx(28);
    const int kTopBtns=7; // 新建/复制/合并图层/上移/下移/动画模式/删除
    pw=std::max(pw, kTopBtns*bw+(kTopBtns-1)*2.f+ImGui::GetStyle().WindowPadding.x*2.f+uiPx(12));
    // (#2757/#13503) 图层名称长度纳入宽度下限: 行宽=状态按钮(×2, 动画模式再+1)+缩略图
    //   +最长显示名文字(截断后实宽)+右端链接图标位; 同样留安全余量。
    // (#2989/#15200) 口径修正: ①量"行实际显示串"— 层名无页前缀时行会前置 "P{n} "
    //   (#14960/#15074), 旧口径只量 layer->name 使前缀宽漏计; ②组内子层行缩进
    //   (renderGroupChildren uiPx(20))把文字起点右移而链接图标仍在面板右缘, 旧口径
    //   未含缩进 → 长名/缩进子层覆盖链条图标(风主实测)。
    float nameW=0.f;
    for(auto&l:ctx.layers){
        if(!l)continue;
        std::string show=(l->page>=0 && layerPageFromName(l->name)<0)
                         ? layerPagePrefix(l->page)+l->name : l->name;
        nameW=std::max(nameW,ImGui::CalcTextSize(layerNameDisplay(show).c_str()).x);
    }
    float rowCells=statusBtnSize+2+statusBtnSize+2+(ctx.animMode?statusBtnSize+2.f:0.f)
                  +thumbSize+4;
    const float childIndent=(ctx.hasPageStructure()||ctx.animMode)?uiPx(20):0.f;
    pw=std::max(pw, rowCells+childIndent+nameW+statusBtnSize+uiPx(6)
                  +ImGui::GetStyle().WindowPadding.x*2.f+uiPx(12));
    // (#2989/#15200) 上限: 长名不再无限撑宽面板(字号放大时尤甚), 超上限的行名由
    // layerNameFitWidth 按可用宽截断补省略号; 按钮行最小宽始终保留。
    pw=std::min(pw, std::max(kTopBtns*bw+(kTopBtns-1)*2.f
                             +ImGui::GetStyle().WindowPadding.x*2.f+uiPx(12),
                             g_viewer.screenW*0.5f));

    // (#15094-1/2) 高度策略: 默认对齐图片显示高度(不再按图层数量自适应);
    // 用户用 grip/边缘拖拽改高后记忆(会话期保持, 不再跟随图片)。
    // 宽度锁定 pw(按钮行+最长名实测, 随字号/语言变), 仅高度可拖。
    float imgL,imgT,imgR,imgB; getImageRect(imgL,imgT,imgR,imgB);
    const float minH=std::max(uiPx(80.f),ImGui::GetFontSize()*4.f);
    const float maxH=std::max(minH,g_viewer.screenH*0.9f);
    const float gripH=std::max(8.f,uiPx(10));   // (#15094-2) 底部高度调节条高
    // ImGui 每个条目在其后追加 ItemSpacing.y: child→调节条之间的间距同样要预留,
    // 否则内容比窗口高出一个间距 → 外层多出一条滚动条(#15094 风主实测双滚动条)
    const float gripGap=ImGui::GetStyle().ItemSpacing.y;
    const float panelH=s_panelUserSized?std::clamp(s_panelUserH,minH,maxH)
                                       :std::clamp(imgB-imgT,minH,maxH);
    // 上一帧用户正在拖拽 resize → psnap 让位原生 resize(#2651), 本帧不得强设尺寸
    const bool resizingPrev=s_rightPanel.snap.resizingLast;
    // 吸附/跟随/拖拽磁吸: 统一管理器 psnap (#2603); 默认吸附侧由isLeftSide记忆
    psnap::frame(s_rightPanel.snap, {/*snapX*/ s_rightPanel.isLeftSide?2:1, /*snapY*/ 3,
                                     /*freeX*/ -1e9f, /*freeY*/ -1e9f,
                                     /*estW*/ pw, /*estH*/ panelH,
                                     /*name*/ "editor_right"});
    ImGui::SetNextWindowSizeConstraints(ImVec2(pw,minH),ImVec2(pw,maxH));
    if(!resizingPrev)ImGui::SetNextWindowSize(ImVec2(pw,panelH),ImGuiCond_Always);
    // AlwaysAutoResize 会让 imgui UpdateWindowManualResize 直接 return(不可拖拽
    // 改尺寸), 故去除 — 尺寸改由本面板显式管理 + 原生 grip/边缘 resize (#15094-2)
    // NoScrollbar/NoScrollWithMouse: 面板内容(按钮行+列表child+调节条)精确填满固定
    // 高度, 外层不该有滚动条; 滚动只发生在 ##layerScroll 列表 child 内 (#15094)
    ImGuiWindowFlags wf=ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings
                      |ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoScrollWithMouse;
    if(!ImGui::Begin(_("图层##EdRight"),nullptr,wf)){finishPanelSnap(s_rightPanel);ImGui::End();return;}
    finishPanelSnap(s_rightPanel);
    // 拖高收尾帧(resizingLast=真且已不在resize): 记录用户高度供后续帧保持
    {
        ImGuiWindow* rw=ImGui::GetCurrentWindowRead();
        if(resizingPrev && !psnap::userResizingWindow(rw)){
            s_panelUserSized=true;
            s_panelUserH=rw->Size.y;
        }
        // (#15094) 自动化快照: 面板高度/用户调高标记(手势状态在列表泵后记录)
        s_panelDbg.panelH=rw->Size.y;
        s_panelDbg.userSized=s_panelUserSized;
        // 外层滚动条核对: outerScrollMax=内容溢出量, outerScrollBarY=是否画外层条(应恒false)
        s_panelDbg.outerScrollMax=rw->ScrollMax.y;
        s_panelDbg.outerScrollBarY=rw->ScrollbarY;
    }
    // (#15094-6) 失焦一次性请求: 把显示序第一个(栈索引最大)选中图层滚动居中
    {
        const bool focused=ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
        if(s_panelWasFocused&&!focused&&s_centerSelIdx<0){
            for(int i=(int)ctx.layers.size()-1;i>=0;i--)
                if(ctx.isLayerSelected(i)){ s_centerSelIdx=i; break; }
        }
        s_panelWasFocused=focused;
    }
    // (#15007-3/#2951/#2974风主令) 每帧幂等兜底重编号: 任何改变图层栈序/增删/组归属的入口
    // (含未被覆盖的边角路径)在面板显示前一帧自愈 — 组号(页id/帧号)连续化与栈序一致;
    // 幂等(无变化零写)。UI 行名每帧直读 layer->name。动画模式=帧号连续化(勿跑页重编号
    // 给帧层加P前缀, #15172改名语义)。
    if(ctx.animMode)ctx.renumberFrames();
    else ctx.renumberPages();
    // (#2791/#13681) 行内改名会话防御: 图层结构变化(删除/导入/undo)后目标索引
    // 越界则放弃会话(输入框随行消失, 不悬挂)
    if (s_renameLayerIdx >= (int)ctx.layers.size()) s_renameLayerIdx = -1;

    ImGui::Separator();

    // 顶部: 添加/复制/合并/删除按钮行 + 棋盘格背景开关
    renderRightTopOps(ctx, bw);
    ImGui::Separator();

    // ── (#2955) 页面结构数据(点击分发与渲染序列共用): 显示页+页列表 ──
    // 在点击分发前计算: curPage=点击前显示页(Ctrl+Shift连续范围多选锚点);
    // pages=层栈序首见页(文档序: renumberPages 连续化)∪无层真实页(按真实页序插位)
    int curPage=-1;
    std::vector<int> pages;
    if(ctx.hasPageStructure()){
        // 换文档: 页面分组展开状态复位(默认全折叠) + 显示页联动复位
        static std::string s_pageDocPath;
        if(s_pageDocPath!=ctx.sourceImagePath){
            s_pageDocPath=ctx.sourceImagePath;
            s_pageExpanded.clear();
            s_lastAutoPage=-2;
            ctx.groupHidden.clear();   // (#15184) 组级显示状态随文档复位
            s_pendingPgLock.clear();   // (#15099-1) 页图标意图随文档复位
        }
        curPage=ctx.currentEditPage();
        // (#15109/#15099-3) 行序=文档序唯一权威 ldDocPageOrder(与 range 连选共用同序,
        // 懒加载到达先后不得打乱面板页序与页号)
        pages=ldDocPageOrder(ctx);
    }

    // (#15094-1/2) 面板高度固定(默认=图片显示高度, 可拖拽改高), 列表区填满
    // 剩余高度减去底部手柄条及其行间距并在内部滚动 — 顶部按钮行固定不滚(#15076-6)
    ImGui::BeginChild("##layerScroll",ImVec2(0.f,std::max(uiPx(40),ImGui::GetContentRegionAvail().y-gripH-gripGap)));
    ImGuiWindow*lw=ImGui::GetCurrentWindow(); // thumbSize/statusBtnSize 已在面板宽度处定出(=列表child窗口)
    // ── 手势泵: 短按竖向位移=滚动跟手+惯性; 长按 armed 后再位移=图层拖动 ──
    lstGesturePump(lw,ImGui::GetTime());
    // (#15094) 自动化快照(本帧泵后即时值): 按下/跟手滚动/长按armed/拖动
    s_panelDbg.pressed=s_lst.pressed;
    s_panelDbg.scrollActive=s_lst.active;
    s_panelDbg.dragMode=s_lst.dragMode;
    s_panelDbg.armed=s_lstRowArmed;
    s_panelDbg.dragFrom=s_lst.dragFrom;
    s_panelDbg.pgDrag=s_lst.pgDrag;      // (#15099-3) 整页拖动
    s_panelDbg.dragPg=s_lst.dragPg;
    // (#15094-4) 图层拖动收尾: 按上一帧算出的目标栈索引移动(锁定层拒绝=toast)
    // (#15099-2) 页工程: 拖动落点始终按"真跨页重组"提交(归宿=目标页), 组行折算的
    // 显式目标页兜底(单层页/无层页邻居推导不出); moveLayer 内部 renumberPages 连续
    // 化页id+重命名全部图层。
    // (#15442 S6) 目标组键=帧号(动画模式): 拖入帧组自动改写 frame+isAnimationFrame
    // (跨组拖动不要求Ctrl), renumberFrames 归一; Ctrl=显式出组(清归宿成公共层)。
    // 被拖层所在的多选连续段整段一起转移(保序)。
    if(!s_lst.pressed&&s_lst.dragCommit){
        s_lst.dragCommit=false;
        const int from=s_lst.dragFrom,to=s_ldTo,grpTo=s_ldPage;
        const bool grpIsFrame=s_ldGrpFrame;
        const bool ctrl=ImGui::GetIO().KeyCtrl;
        s_lst.dragFrom=-1; s_ldTo=-1; s_ldPage=-1; s_ldGrpFrame=false;
        if(from>=0&&from<(int)ctx.layers.size()){
            // (#15442需求4) 被拖层所在多选连续段: 整段一起转移(保序); 单选=单层
            int lo=from,hi=from;
            if(ctx.multiSelectIndices.count(from)){
                while(lo>0&&ctx.multiSelectIndices.count(lo-1))lo--;
                while(hi+1<(int)ctx.layers.size()&&ctx.multiSelectIndices.count(hi+1))hi++;
            }
            bool lockOK=true;
            for(int i=lo;i<=hi;i++)
                if(!ctx.layers[i]||ctx.layers[i]->locked){lockOK=false;break;}
            if(!lockOK)g_viewer.showToast(_("该图层无法移动位置"));
            else if(grpIsFrame){
                // ── 帧归宿(动画模式): 块移动 + frame改写 + renumberFrames ──
                std::vector<Layer*> seg;
                for(int i=lo;i<=hi;i++)seg.push_back(ctx.layers[i].get());
                Layer* dragPtr=ctx.layers[from].get();
                bool moved=false,blocked=false;
                if(to>=0&&to!=from){
                    if(hi==lo){
                        // 单层=moveLayer 原链路(栈移动+选择重映射; 页逻辑在动画文档恒跳过)
                        if(layerMoveOK(ctx,from,to)){
                            ctx.moveLayer(from,to,true);
                            moved=true;
                        } else { g_viewer.showToast(_("该图层无法移动位置")); blocked=true; }
                    }else{
                        // 多选段: to=erase(from)后单层插入位 → 原坐标边界, 整段平移
                        const int n=(int)ctx.layers.size();
                        const int b=(to>=n-1)?-1:(to+(to>=from?1:0));
                        moved=ldMoveSegment(ctx,lo,hi,b);
                        if(moved&&dragPtr)              // 被拖层成为活动层(同 moveLayer)
                            for(int i=0;i<(int)ctx.layers.size();i++)
                                if(ctx.layers[i].get()==dragPtr){ctx.activeLayerIdx=i;break;}
                    }
                }
                // 帧归宿改写(段内全体): 入组=frame=grpTo+isAnimationFrame; Ctrl=出组清
                const int frameBefore=dragPtr?dragPtr->frame:-2;   // 被拖层原帧(判进组)
                bool any=false;
                if(!blocked)for(Layer*mv:seg){
                    if(!mv)continue;
                    if(ctrl){
                        if(mv->frame>=0){mv->frame=-1;mv->isAnimationFrame=false;any=true;}
                    }else if(grpTo>=0&&mv->frame!=grpTo){
                        mv->frame=grpTo;mv->isAnimationFrame=true;any=true;
                    }
                }
                if(moved||any){
                    ctx.renumberFrames();         // 幂等归一(帧段连续化, 隔断层拆段自愈)
                    ctx.markDirty();
                    if(any){                      // 帧归宿变化影响该帧画布合成
                        ctx.compositeDirty=true;
                        s_suppressAutoExclusive=true;   // 跨帧组拖动: 抑制自动切显示帧
                    }
                    // (#15442需求6) 被拖层进组(帧归宿变为新帧)→画布显示切到该帧:
                    // renumber后帧号可能重排(原组清空塌缩), 取被拖层最终frame;
                    // S2帧时钟=显示帧唯一来源 → seek时钟到该帧起始(暂停态tick同样
                    // 把animFrameCur映射回时钟帧, 仅改独显会被回拉); 出组(frame<0)不切
                    if(dragPtr&&dragPtr->frame>=0&&dragPtr->frame!=frameBefore){
                        ctx.svgAnimTime=ldFrameStartTime(ctx,dragPtr->frame);
                        ctx.setDisplayFrameExclusive(dragPtr->frame);
                    }
                    pushHistorySnapshot();
                    g_viewer.needsUpdate=true;
                }
            }else{
                // ── 页归宿(页工程): 单层=原链路; 多选段=整段块移动+整段页改写 ──
                const int fromPage=ldLayerPageOf(ctx,from);
                std::vector<Layer*> seg;
                for(int i=lo;i<=hi;i++)seg.push_back(ctx.layers[i].get());
                if(to>=0&&to!=from){
                    if(hi==lo){
                        if(layerMoveOK(ctx,from,to)){
                            ctx.moveLayer(from,to,true);
                            if(grpTo>=0){
                                Layer*mv=(to>=0&&to<(int)ctx.layers.size())?ctx.layers[to].get():nullptr;
                                if(mv&&(mv->page>=0?mv->page:ctx.pdfEditPage)!=grpTo){
                                    setLayerPage(ctx,mv,grpTo);
                                    ctx.renumberPages();
                                }
                            }
                            // (#15106-4) 跨页拖动: 抑制随后的切页独显 — 原页层保持可见/展开
                            if(ldLayerPageOf(ctx,to)!=fromPage)s_suppressAutoExclusive=true;
                            pushHistorySnapshot();
                            g_viewer.needsUpdate=true;
                        } else g_viewer.showToast(_("该图层无法移动位置"));
                    }else{
                        // (#15442需求4) 多选连续段: 整段块移动+整段页归宿改写(保序)
                        const int n=(int)ctx.layers.size();
                        const int b=(to>=n-1)?-1:(to+(to>=from?1:0));
                        const bool moved=ldMoveSegment(ctx,lo,hi,b);
                        bool pgChg=false;
                        if(grpTo>=0){
                            for(Layer*mv:seg){
                                if(mv&&(mv->page>=0?mv->page:ctx.pdfEditPage)!=grpTo){
                                    setLayerPage(ctx,mv,grpTo);
                                    pgChg=true;
                                }
                            }
                            ctx.renumberPages();
                        }
                        if(moved||pgChg){
                            ctx.markDirty();
                            ctx.compositeDirty=true;
                            if(pgChg)s_suppressAutoExclusive=true;
                            pushHistorySnapshot();
                            g_viewer.needsUpdate=true;
                        }
                    }
                } else if(grpTo>=0&&grpTo!=fromPage){
                    // (#15109) 落点=自身索引(拖入相邻空页/组边缘时边界折算重合): 栈位置不动
                    // 但页归属必须提交, 否则拖入其他页毫无反应
                    bool pgChg=false;
                    for(Layer*mv:seg){
                        if(mv&&(mv->page>=0?mv->page:ctx.pdfEditPage)!=grpTo){
                            setLayerPage(ctx,mv,grpTo);
                            pgChg=true;
                        }
                    }
                    if(pgChg){
                        ctx.renumberPages();
                        ctx.markDirty();
                        ctx.compositeDirty=true;
                        s_suppressAutoExclusive=true;
                        pushHistorySnapshot();
                        g_viewer.needsUpdate=true;
                    }
                }
            }
        }
    }
    // (#15099-3) 整页拖动收尾: 按上一帧算出的页组边界块移动页段
    if(!s_lst.pressed&&s_lst.pgCommit){
        s_lst.pgCommit=false;
        const int page=s_lst.dragPg,b=s_ldPgB;
        s_lst.dragPg=-1; s_ldPgB=-2;
        if(page>=0){
            if(b>=0||b==-1){
                if(ldMoveGroupSegment(ctx,page,b)){
                    pushHistorySnapshot();
                    g_viewer.needsUpdate=true;
                } else dbgPrint("[editor#15099] 组块移动失败 g=%d b=%d(组段不连续或no-op)\n",page,b);
            }
        }
    }
    // 本帧图层行采集(拖动指示线槽位/失焦居中定位共用, 文档显示序 顶→底)
    s_ldDisp.clear(); s_ldTop.clear(); s_ldBot.clear();
    s_ldKind.clear(); s_ldRef.clear();
    // 手势释放帧: 执行延迟的行点击(选中/可见性/锁定/动画帧)
    if(!s_lst.pressed&&s_lst.clickRow>=0){
        if(s_lst.suppressClick){
            // 手势刚结束 → 吞掉这次点击
        } else {
            int ci=s_lst.clickRow;
            if(ci>=0&&ci<(int)ctx.layers.size()){
                Layer*cl=ctx.layers[ci].get();
                switch(s_lst.clickKind){
                case 1:{ // 可见性: (#2756风主令#13500) 只切换被点击的图层, 不再连带所有选中层
                    cl->visible=!cl->visible;
                    // (#15184风主令"点击才切换为可见") 点亮层且其所属组被组级隐藏
                    // → 同步点亮所在组(组行眼睛/组显示), 用户单层意图不被组级拦截;
                    // 熄灭层不动组(组显示继续, 层级隐藏=单层独立状态)
                    if(cl->visible){
                        ctx.setGroupShown(grpKeyOf(ctx,*cl), true);   // (#15235) 统一入口
                    }
                    ctx.markDirty();
                    // (#2952 D3) 页归属工程的层可见性 → 背景删除集重同步
                    // (对象层隐藏=背景剥除该对象=真图层语义; 文本层隐藏=其项
                    // 原文从背景剥除), 普通图层不触发(baseline 空→no-op)
                    if (cl->page >= 0) editor::editorPageBgResync(cl->page);
                    // 参与集合(visible||选中)变化 → overlay曲线列表与派生蒙版/选区重建
                    syncOverlayFromCurveLayers();
                    // (#2759/#13506) 点击帧ImGui已按旧状态建帧, 强制下帧重绘=线框即时显隐
                    g_viewer.needsUpdate=true;
                    break;}
                case 2:{ // 锁定
                    bool newLocked=!cl->locked;
                    auto sel=ctx.getSelectedIndices();
                    if(sel.size()>1){for(int si:sel)if(si>=0&&si<(int)ctx.layers.size())ctx.layers[si]->locked=newLocked;}
                    else cl->locked=newLocked;
                    ctx.markDirty();
                    break;}
                case 3:{ // 动画帧标记(#2974/#15159-3风主令): 渲染参与开关 —
                    //        是否渲染到动画帧由动画标记决定(可见标记=编辑态显示);
                    //        帧图层组归属(frame)与栈位置保持, 不脱离不移动。
                    //        开启且无归属=归当前帧(加入组); 已有归属保持原帧(再开恢复原组)。
                    bool newAF=!cl->isAnimationFrame;
                    auto sel=ctx.getSelectedIndices();
                    auto applyAF=[&](Layer*sl){
                        if(!sl)return;
                        sl->isAnimationFrame=newAF;
                        if(newAF&&sl->frame<0)
                            sl->frame=(ctx.animFrameCur>=0?ctx.animFrameCur:0);
                    };
                    if(sel.size()>1){for(int si:sel)if(si>=0&&si<(int)ctx.layers.size())
                        applyAF(ctx.layers[si].get());}
                    else applyAF(cl);
                    ctx.renumberFrames();   // 幂等自愈(frame未变时零操作)
                    ctx.markDirty();
                    pushHistorySnapshot();
                    break;}
                case 4:{ // 链接图标: 图层多选toggle (同Ctrl点选; 锁定层同样可多选)
                    // (#14072-7风主令) 长按(≥0.45s且未滚动)=Shift式连续选中(区间)
                    double held=ImGui::GetTime()-s_lst.pressT;
                    if(held>=0.45&&!s_lst.active){
                        int lo=std::min(pgRangeLo(ctx,ctx.activeLayerIdx),ci),hi=std::max(ctx.activeLayerIdx,ci);
                        if(ctx.multiSelectIndices.empty())ctx.multiSelectIndices.insert(ctx.activeLayerIdx);
                        for(int k=lo;k<=hi;k++)ctx.multiSelectIndices.insert(k);
                        // 区间选择以原活动层为锚点, active不变
                    } else {
                        if(ctx.multiSelectIndices.empty())ctx.multiSelectIndices.insert(ctx.activeLayerIdx);
                        if(ctx.multiSelectIndices.count(ci))ctx.multiSelectIndices.erase(ci);
                        else ctx.multiSelectIndices.insert(ci);
                        ctx.activeLayerIdx=ci;
                    }
                    // (#2759) 选中变化影响隐藏线框层参与集与编辑范围 → 强制下帧刷新
                    g_viewer.needsUpdate=true;
                    break;}
                default:{ // 选中
                    int i=ci;
                    if(s_lst.clickCtrl){
                        if(ctx.multiSelectIndices.empty())ctx.multiSelectIndices.insert(ctx.activeLayerIdx);
                        if(ctx.multiSelectIndices.count(i))ctx.multiSelectIndices.erase(i);
                        else ctx.multiSelectIndices.insert(i);
                        ctx.activeLayerIdx=i;
                    } else if(s_lst.clickShift){
                        int lo=std::min(pgRangeLo(ctx,ctx.activeLayerIdx),i),hi=std::max(ctx.activeLayerIdx,i);
                        if(ctx.multiSelectIndices.empty())ctx.multiSelectIndices.insert(ctx.activeLayerIdx);
                        for(int k=lo;k<=hi;k++)ctx.multiSelectIndices.insert(k);
                    } else {
                        ctx.multiSelectIndices.clear();
                        ctx.activeLayerIdx=i;
                        // (#14960需求⑥/#2950) 点击文本图层→自动激活工具面板
                        // "文本"标签页(切 Text 工具; reset 顺带提交文本编辑会话)
                        if(cl&&cl->isTextLayer&&ctx.currentTool!=Tool::Text){
                            ctx.currentTool=Tool::Text;
                            editorResetInteractionState();
                        }
                    }
                    // (#2759) 选中变化影响隐藏线框层参与集与编辑范围(蒙版/选区/
                    // 线框显隐) → 强制下帧刷新
                    g_viewer.needsUpdate=true;
                    break;}
                }
            }
        }
        s_lst.clickRow=-1;
        s_lst.clickKind=0;
        s_lst.clickCtrl=s_lst.clickShift=false;
        s_lst.suppressClick=false;
    }
    // (#2955) 页面行点击分发(clickRow=-2 页行标记): 释放帧统一执行(滚动手势吞掉)
    // kind 编号与图层行同款: 1=眼睛 2=锁定 4=链接(右端); 0=行主体(折叠/展开)
    if(!s_lst.pressed&&s_lst.clickRow==-2){
        if(s_lst.suppressClick){
            // 手势刚结束 → 吞掉这次点击
            dbgPrint("[editor#15078] 页行点击被手势吞掉 pg=%d\n",s_lst.clickPage);
        } else {
            const int pg=s_lst.clickPage;
            dbgPrint("[editor#15078] 页行分发 kind=%d pg=%d ctrl=%d shift=%d\n",
                     s_lst.clickKind,pg,(int)s_lst.clickCtrl,(int)s_lst.clickShift);
            switch(s_lst.clickKind){
            case 0:{ // (#15078) 组行主体: 递归选中该组全部内部图层+展开+切显示组
                dbgPrint("[editor#15078] case0执行 pg=%d 总层数=%zu\n",
                         pg,ctx.layers.size());
                // (#15106-5风主令) 组行=图层: Ctrl/Shift 走与图层行同款选择语义
                // (Ctrl=整组集合toggle 同链条; Shift/Ctrl+Shift=锚点→组顶连续区间),
                // 不再把"多组可见/展开/抑制独显"塞进选择操作 — 可见性归眼睛按钮。
                if(s_lst.clickCtrl||s_lst.clickShift){
                    groupSelectUnified(ctx,pg,s_lst.clickShift);
                    syncOverlayFromCurveLayers();
                    g_viewer.needsUpdate=true;
                    break;
                }
                std::vector<int> tPages;
                tPages.push_back(pg);
                ctx.multiSelectIndices.clear();
                for(int p:tPages){
                    s_pageExpanded.insert(p);   // 展开(自动展开集每帧重算兜底)
                    if(!ctx.animMode)ctx.lazyLoadPagePixels(p);  // 惰性加载该页图层数据(帧组层恒在不需)
                    bool anyLayer=false,anyReal=false;
                    for(int k=(int)ctx.layers.size()-1;k>=0;k--){
                        Layer*pl=ctx.layers[k]?ctx.layers[k].get():nullptr;
                        if(!pl)continue;
                        if(grpKeyOf(ctx,*pl)!=p)continue;
                        anyLayer=true;
                        if(!pl->pageBgStratum)anyReal=true;   // 派生背景层不算该页内容
                        // (#15184风主令) 组行点击/选中只做递归选中, 不再递归改子层
                        // visible — 组显示由组头联动独显(下方 currentEditXxx 变化→
                        // setDisplayXxxExclusive 改组级 groupHidden)完成
                        ctx.multiSelectIndices.insert(k);   // (#15078) 递归选中组内全部图层
                    }
                    if(!anyLayer){
                        // (#15065) 该页无层(PDF源未加载页): 主动发起惰性页背景渲染
                        // 请求(无层页无法成为显示页→pollPageBackground不会自动请求,
                        // 鸡生蛋), 收割建层后由 pendingDisplayPage 帧轮询切换显示页。
                        // 动画帧组无懒加载(空组直接跳过)。
                        if(!ctx.animMode){
                            editorRequestPageBackground(ctx,p);
                            ctx.pendingDisplayPage=p;
                            g_viewer.showToast(_("正在加载页面…"),g_config.toastDuration);
                        }
                    }
                    if(!anyReal&&!ctx.animMode){
                        // (#2960/#15065) 该页图层数据未增量提取(懒加载: 首次只提取
                        // 入口页; 或仅剩派生背景层)→发起 #pgN 片段提取, 收割并入后
                        // 由 pendingSelectPages 补递归全选该页全部图层(#15078语义)
                        editorRequestPageLayers(ctx,p);
                        ctx.pendingSelectPages[p]=false;   // 全选该页(exclusive/toggle收割)
                        if(!s_lst.clickCtrl&&!s_lst.clickShift)ctx.pendingSelectExclusive=true;
                    }
                    // (#15442 S6) 帧行点击=显式切显示帧: 跨组拖动后的suppress残留使
                    // 派生链漏切(newCur==s_lastAutoPage, 目标帧行首次点击无反应),
                    // 直接独显目标帧(帧组层恒在, 无页工程懒加载时序);
                    // S2帧时钟=显示帧唯一来源 → 必须seek时钟到目标帧起始,
                    // 否则editorSvgAnimTick把显示帧映射回时钟帧(回拉, 暂停态同样)
                    if(ctx.animMode){
                        ctx.svgAnimTime=ldFrameStartTime(ctx,p);
                        ctx.setDisplayFrameExclusive(p);
                    }
                }
                // active=最后目标组顶层(栈内最大索引; currentEditPage/currentEditFrame
                // 派生→画布显示组联动独显切换)
                for(int k=(int)ctx.layers.size()-1;k>=0;k--){
                    Layer*pl=ctx.layers[k]?ctx.layers[k].get():nullptr;
                    if(!pl)continue;
                    int g=grpKeyOf(ctx,*pl);
                    if(std::find(tPages.begin(),tPages.end(),g)==tPages.end())continue;
                    ctx.activeLayerIdx=k;
                    break;
                }
                ctx.markDirty();
                syncOverlayFromCurveLayers();
                g_viewer.needsUpdate=true;
                break;}
            case 1:{ // 组眼睛(#15184风主令): 组(帧/页)自身的可见标记 — 只切该组
                // 组键在 groupHidden 的隐藏态, 不递归改子层 visible; 组显示与层
                // visible 正交(渲染=组显示&&层visible), 用户单层独立状态不被破坏。
                // (#15235风主令) 统一入口 setGroupShown/toggleGroupShown: 改集合的
                // 同时失效场景纹理与合成缓存(旧版只改集合 → 画面毫无变化)
                const bool nowHidden = !ctx.toggleGroupShown(pg);   // 显示→隐藏
                // (#15099-1/#15106-1) 懒加载未到页(0层): 点亮时发起背景+图层提取
                // (组标记已即时生效, 层到达即显示); 隐藏无需加载。帧组无懒加载。
                bool anyLayer=false;
                for(auto&l:ctx.layers){
                    if(!l)continue;
                    if(grpKeyOf(ctx,*l)==pg){anyLayer=true;break;}
                }
                if(!anyLayer&&!ctx.animMode&&!nowHidden){
                    editorRequestPageBackground(ctx,pg);
                    editorRequestPageLayers(ctx,pg);
                    g_viewer.showToast(_("正在加载页面…"),g_config.toastDuration);
                }
                ctx.markDirty();
                syncOverlayFromCurveLayers();
                g_viewer.needsUpdate=true;
                break;}
            case 2:{ // 组锁定(图层行同款按钮): 整组所有图层锁定一起切换
                bool anyLock=false,anyLayer=false;
                for(auto&l:ctx.layers){
                    if(!l)continue;
                    if(grpKeyOf(ctx,*l)!=pg)continue;
                    anyLayer=true;
                    if(l->locked){anyLock=true;break;}
                }
                // (#15099-1) 懒加载未到页(0层): 发起提取+记意图, 收割建层后应用
                if(!anyLayer){
                    if(!ctx.animMode){
                        s_pendingPgLock[pg]=!anyLock;
                        editorRequestPageLayers(ctx,pg);
                        g_viewer.showToast(_("正在加载页面…"),g_config.toastDuration);
                    }
                    break;
                }
                for(auto&l:ctx.layers){
                    if(!l)continue;
                    if(grpKeyOf(ctx,*l)!=pg)continue;
                    l->locked=!anyLock;
                }
                g_viewer.needsUpdate=true;
                break;}
            case 4:{ // (#15106-5) 组链接=图层行同款多选语义: 短按=整组集合toggle
                //         (同Ctrl点击), 长按(≥0.45s且未滚动)=锚点→组顶区间连续选中
                groupSelectUnified(ctx,pg,(ImGui::GetTime()-s_lst.pressT)>=0.45&&!s_lst.active);
                syncOverlayFromCurveLayers();
                g_viewer.needsUpdate=true;
                break;}
            }
        }
        s_lst.clickRow=-1;
        s_lst.clickKind=0;
        s_lst.clickPage=-1;
        s_lst.clickCtrl=s_lst.clickShift=false;
        s_lst.suppressClick=false;
    }
    // (#15099-1/#15184) 页图标锁定意图收割: 懒加载建层(或提取失败仅剩背景层)
    // 后应用到该页全部层 — 判定口径同 pendingSelectPages 收割(真实层>0 或
    // pageFragFailed)。组眼睛(可见)已改组级 groupHidden 即时生效, 无需收割。
    if(!s_pendingPgLock.empty()){
        auto pageHasLayers=[&](int p)->bool{
            int cnt=0,real=0;
            for(auto&l:ctx.layers){
                if(!l)continue;
                if((l->page>=0?l->page:ctx.pdfEditPage)!=p)continue;
                cnt++;
                if(!l->pageBgStratum)real++;
            }
            return cnt>0&&(real>0||ctx.pageFragFailed.count(p)>0);
        };
        std::vector<int>done;
        for(auto&kv:s_pendingPgLock)
            if(pageHasLayers(kv.first))done.push_back(kv.first);
        for(int p:done){
            const bool v=(s_pendingPgLock[p]!=0);
            for(auto&l:ctx.layers){
                if(!l)continue;
                if((l->page>=0?l->page:ctx.pdfEditPage)!=p)continue;
                l->locked=v;
            }
            s_pendingPgLock.erase(p);
        }
        if(!done.empty()){
            ctx.markDirty();
            syncOverlayFromCurveLayers();
            g_viewer.needsUpdate=true;
        }
    }
    // (#15106-1) 可见的非显示页缺背景层 → 补发惰性背景渲染(单飞串行)
    ldEnsureVisiblePageBg(ctx);
    static int s_ctxMenuLayerIdx=-1; // 右键菜单目标图层
    bool openLayerCtxMenu=false;     // 本帧右键请求(循环后窗口级OpenPopup)
    // (#15076-3) 自动展开集: 显示组(当前页/当前帧) ∪ 有可见层的组 ∪ 有选中层的组(必须展开);
    // 其余组自动折叠(每帧重算 — 符合条件的组无法保持折叠)。
    // (#15073) 显示组切换联动: 默认选中的组才显示(目标组层全可见, 其他组层全隐藏);
    // Ctrl/Shift多组点击(s_suppressAutoExclusive)跳过本次独显保持多组同显。
    // (#2974风主令#15170/#15171) 帧图层与页面图层同等处理: 展开集/自动独显共用
    // 一条代码路径, 组键=grpKeyOf(动画模式=帧号, 页工程=页号)。
    const bool grpMode = ctx.animMode ? (ctx.animFrameCount() > 0) : ctx.hasPageStructure();
    if(grpMode){
        // (#15065) 待切换页收割检查: 页行点击无层页发起背景请求后, 收割建层
        // (pollPageBackground)完成 → active切到该页顶层(→currentEditPage变→联动
        // 独显→显示页完成切换)。连点页时请求被单飞顶掉 → 轮询帧补发; 失败页
        // (插件渲染失败备忘)清pending防挂死。动画帧组无懒加载, 页专属。
        if(!ctx.animMode && ctx.pendingDisplayPage>=0){
            const int pdp=ctx.pendingDisplayPage;
            bool switched=false;
            // (#15099-2"点击页面图层没有递归选中其所有图层") 切显示页收割必须与页行
            // 主体点击同口径 — 递归选中该页**全部**图层; 原 `multiSelectIndices={k}`
            // 只留顶层一个图层, 把 pendingSelectPages 收割刚建好的整页选中集冲掉(严重回退),
            // 也让后续 Ctrl+Shift 连选的"整页锚点"判定失效(pgRangeLo 见锚点页未全选→漏选)。
            // (#15184) 只做递归选中, 不递归改子层 visible — 组显示由 activeLayerIdx=
            // 顶层 → currentEditPage 变化 → 下方联动独显(组级 groupHidden)完成。
            int top=-1;
            for(int k=(int)ctx.layers.size()-1;k>=0;k--){
                Layer*pl=ctx.layers[k]?ctx.layers[k].get():nullptr;
                if(!pl)continue;
                if((pl->page>=0?pl->page:ctx.pdfEditPage)!=pdp)continue;
                ctx.multiSelectIndices.insert(k);
                if(top<0)top=k;
                switched=true;
            }
            if(switched){
                ctx.activeLayerIdx=top;
                ctx.pendingDisplayPage=-1;
                g_viewer.needsUpdate=true;
            }
            if(!switched&&ctx.pageBgReqPage<0){
                if(ctx.pageBgFailed.count(pdp))ctx.pendingDisplayPage=-1;
                else editorRequestPageBackground(ctx,pdp);
            }
        }
        s_pageExpanded.clear();   // (#2974) 帧/页共用展开集(两模式互斥, 组键不冲突)
        const int curG=ctx.animMode?ctx.animFrameCur:curPage;
        if(curG>=0)s_pageExpanded.insert(curG);
        for(int k=0;k<(int)ctx.layers.size();k++){
            const Layer*pl=ctx.layers[k].get();
            if(!pl)continue;
            const int g=grpKeyOf(ctx,*pl);
            if(g<0)continue;
            // (#15184) 可见层=组显示(groupHidden外)&&层visible(用户单层状态);
            // 组隐藏(组眼睛off/独显非当前组)不自动展开
            if((pl->visible&&ctx.groupHidden.count(g)==0)||ctx.isLayerSelected(k))
                s_pageExpanded.insert(g);
        }
        // 组头联动独显: currentEditFrame/currentEditPage 由选中/活动层派生,
        // 变化即切独显(动画帧组=setDisplayFrameExclusive, 页=setDisplayPageExclusive)
        const int newCur=ctx.animMode?ctx.currentEditFrame():ctx.currentEditPage();
        if(newCur!=s_lastAutoPage){
            s_lastAutoPage=newCur;
            if(s_suppressAutoExclusive)s_suppressAutoExclusive=false;
            else if(newCur>=0){
                if(ctx.animMode)ctx.setDisplayFrameExclusive(newCur);
                else ctx.setDisplayPageExclusive(newCur);
            }
        }
    }
    const float pageRowH=thumbSize+4;
    int pageOrd=0;   // (#15074) 页显示序(1-based): 页行兜底与层名 ordinal 前缀同口径(旧=内部id, 大页数文档插入页显示"P56"实际在显示位2)
    // (#15076-2) 层行渲染体(独立函数体): 页面结构工程=页行下方穿插渲染(页循环
    // 内调用), 普通工程=全层循环; 缩进由调用方 SetCursorPosX 预置(页组子层级20px)
    auto renderLayerRow=[&](int i){
        auto&layer=ctx.layers[i];ImGui::PushID(i);
        bool isSel=ctx.isLayerSelected(i);
        ImVec2 rowStart=ImGui::GetCursorScreenPos();
        float contentW=ImGui::GetContentRegionAvail().x;
        float rowH=thumbSize+4;

        // 先放一个整行InvisibleButton用于点击/拖拽
        ImGui::InvisibleButton("##row",ImVec2(contentW,rowH));
        bool rowHover=ImGui::IsItemHovered();
        bool rowActive=ImGui::IsItemActive();
        bool rowClicked=ImGui::IsItemClicked();       // press frame
        bool rowReleased=ImGui::IsMouseReleased(0)&&rowHover; // release over row
        ImVec2 rowEnd=ImGui::GetItemRectMax();

        // 提前计算可见性/锁定按钮区域，用于排除点击选中
        // 动画模式: 锁定右侧再预留一个动画帧开关占位
        // 链接图标(未锁定层): 行右端多选开关占位
        float visBtnOffset2=(thumbSize-statusBtnSize)*0.5f;
        ImVec2 _visTL={rowStart.x, rowStart.y+visBtnOffset2};
        ImVec2 _visBR={rowStart.x+statusBtnSize, rowStart.y+visBtnOffset2+statusBtnSize};
        ImVec2 _propTL={_visBR.x+2.f, _visTL.y};
        ImVec2 _propBR={_propTL.x+statusBtnSize, _visBR.y};
        ImVec2 _afTL=_propBR, _afBR=_propBR; // 动画帧按钮区(空=非动画模式)
        if(ctx.animMode){
            _afTL={_propBR.x+2.f,_visTL.y};
            _afBR={_afTL.x+statusBtnSize,_visBR.y};
        }
        ImVec2 _lnkTL={rowStart.x+contentW-statusBtnSize, rowStart.y+visBtnOffset2};
        ImVec2 _lnkBR={rowStart.x+contentW, rowStart.y+visBtnOffset2+statusBtnSize};
        const ImVec2& mp=ImGui::GetIO().MousePos;
        bool _onVisBtn = mp.x>=_visTL.x&&mp.x<=_visBR.x&&mp.y>=_visTL.y&&mp.y<=_visBR.y;
        bool _onPropBtn= mp.x>=_propTL.x&&mp.x<=_propBR.x&&mp.y>=_propTL.y&&mp.y<=_propBR.y;
        bool _onAfBtn  = ctx.animMode&&mp.x>=_afTL.x&&mp.x<=_afBR.x&&mp.y>=_afTL.y&&mp.y<=_afBR.y;
        bool _onLnkBtn = mp.x>=_lnkTL.x&&mp.x<=_lnkBR.x&&mp.y>=_lnkTL.y&&mp.y<=_lnkBR.y;

        // ── 触摸手势: 按下即锁存(短按拖动=滚动, 长按 armed 后位移=图层拖动) ──
        if(rowClicked && !s_lst.pressed){
            s_lst.pressed=true;
            s_lst.active=false;
            s_lst.pressX=mp.x; s_lst.pressY=mp.y;
            s_lst.pressT=ImGui::GetTime();
            s_lst.pressScroll=lw->Scroll.y;
            s_lst.hist.clear();
            s_lstRowArmed=false;
            s_lst.dragFrom=-1;
            s_lst.dragPg=-1;    // (#15099-3) 图层行非页拖动源
            s_panelDbg.followCnt=0; s_panelDbg.lastTarget=-1.f;  // 诊断计数随新按下复位
            s_lstFlingVel=0.f; // new press kills fling
        }
        // 点击延迟到释放执行(滚动手势会吞掉) — 记录意图
        if(rowClicked && s_lst.clickRow<0){
            s_lst.clickRow=i;
            s_lst.clickKind=0;
            if(_onVisBtn)       s_lst.clickKind=1;
            else if(_onPropBtn) s_lst.clickKind=2;
            else if(_onAfBtn)   s_lst.clickKind=3;
            else if(_onLnkBtn)  s_lst.clickKind=4;
            s_lst.clickCtrl=ImGui::GetIO().KeyCtrl;
            s_lst.clickShift=ImGui::GetIO().KeyShift;
            // (#15094-4) 拖动源: 仅行主体(非图标按钮)长按后可拖动重排序
            s_lst.dragFrom=(s_lst.clickKind==0)?i:-1;
            s_lst.dragPg=-1;   // (#15099-3) 图层行非页拖动源
        }
        // release 判定: 按下时的行释放时仍悬停 → 释放帧由上方统一执行/吞掉
        (void)rowReleased;
        // (#15094-4) 不再把图层行作为 ImGui 拖放目标: 长按拖动由自绘指示线定位。
        // 采集行矩形(文档显示序 顶→底)供槽位/指示线计算与失焦居中定位。
        // (#15099-2) 统一行: 图层行 kind=0/ref=栈索引(槽位跨页折算用)。
        s_ldDisp.push_back(i);
        s_ldTop.push_back(rowStart.y);
        s_ldBot.push_back(rowStart.y+rowH);
        s_ldKind.push_back(0);
        s_ldRef.push_back(i);
        if(s_ldDisp.empty()&&s_ldTop.empty())s_panelDbg.rowLeft=rowStart.x;  // 行起点X(图标按钮命中用)
        // (#15094-6) 失焦居中: 把该行滚到列表可视区中央(一次性, 消费后清除)
        if(s_centerSelIdx==i){
            const float visH=std::max(1.f,lw->Size.y);
            const float cY=rowStart.y-lw->Pos.y+lw->Scroll.y+rowH*0.5f;
            ImGui::SetScrollY(lw,std::clamp(cY-visH*0.5f,0.f,lw->ScrollMax.y));
            s_centerSelIdx=-1;
        }
        // 右键: 打开图层上下文菜单 (未选中则先选中该图层)
        // 注意: 循环内处于PushID(i)作用域, OpenPopup的ID会混入行ID导致
        // 与循环外窗口级BeginPopup("##layerCtxMenu")不匹配 → 只置标志,
        // 循环结束后在窗口级统一OpenPopup
        if(rowHover && !s_lst.pressed && s_lst.clickRow<0 &&
           ImGui::IsMouseReleased(ImGuiMouseButton_Right) && !ImGui::IsMouseDragPastThreshold(1)){
            if(!ctx.isLayerSelected(i)){ ctx.activeLayerIdx=i; ctx.multiSelectIndices.clear(); }
            s_ctxMenuLayerIdx=i;
            openLayerCtxMenu=true;
        }

        ImDrawList*wdl=ImGui::GetWindowDrawList();
        // 选中高亮边框
        if(isSel){
            wdl->AddRect(rowStart-ImVec2(2,1),{rowStart.x+contentW+2,rowStart.y+rowH+1},
                IM_COL32(80,150,255,200),3.f,2.f,0);
        } else if(rowHover){
            wdl->AddRect(rowStart-ImVec2(2,1),{rowStart.x+contentW+2,rowStart.y+rowH+1},
                IM_COL32(60,60,70,120),3.f,1.f,0);
        }
        // (#15094-4) 长按行高亮: armed=蓝色呼吸(提示可拖), 拖动中=橙色框+淡底
        if(s_lst.pressed&&s_lst.pressX>=rowStart.x&&s_lst.pressX<=rowStart.x+contentW
           &&s_lst.pressY>=rowStart.y&&s_lst.pressY<=rowStart.y+rowH){
            if(s_lst.dragMode&&s_lst.dragFrom==i){
                wdl->AddRectFilled(rowStart,{rowStart.x+contentW,rowStart.y+rowH},
                                   IM_COL32(255,152,0,70),3.f);
                wdl->AddRect(rowStart-ImVec2(2,1),{rowStart.x+contentW+2,rowStart.y+rowH+1},
                             kDropIndCol,3.f,2.5f,0);
            } else if(s_lstRowArmed){
                float pulse=0.5f+0.5f*sinf((float)ImGui::GetTime()*6.f);
                wdl->AddRect(rowStart-ImVec2(2,1),{rowStart.x+contentW+2,rowStart.y+rowH+1},
                    IM_COL32(80,150,255,(int)(120+100*pulse)),3.f,2.f,0);
            }
        }

        // 可见性按钮 (检测鼠标是否在可见性按钮区域, 不触发选中)
        float visBtnOffset=(thumbSize-statusBtnSize)*0.5f;
        ImVec2 visBtnTL={rowStart.x, rowStart.y+visBtnOffset};
        ImVec2 visBtnBR={rowStart.x+statusBtnSize, rowStart.y+visBtnOffset+statusBtnSize};
        bool visHover = rowHover && ImGui::GetIO().MousePos.x>=visBtnTL.x && ImGui::GetIO().MousePos.x<=visBtnBR.x
                       && ImGui::GetIO().MousePos.y>=visBtnTL.y && ImGui::GetIO().MousePos.y<=visBtnBR.y;
        // 绘制可见性图标 (#15184): 图标态=有效可见性(组显示&&层visible, 同渲染
        // 口径所见即所得) — 组隐藏时子层眼睛灭(点击组行/点亮组眼睛即恢复);
        // 层visible 用户单层状态由点击语义独立保留
        const bool effVis=layer->visible&&groupOnDisplay(ctx,layer.get());
        EdIcon visIcon=effVis?EDI_Visible:EDI_Hidden;
        ImU32 visCol=visHover?eIcHi(255):eIc(255);
        if(visHover)wdl->AddRectFilled(visBtnTL,visBtnBR,eHov(180),3.f);
        drawIcon(wdl,visIcon,{(visBtnTL.x+visBtnBR.x)*0.5f,(visBtnTL.y+visBtnBR.y)*0.5f},statusBtnSize*0.72f,visCol);
        if(visHover)uiTip("%s",effVis?_("可见"):_("隐藏"));
        // 可见性点击已由延迟点击机制统一处理 (见 release 分发, kind=1)

        // 属性按钮: 可见性右侧第二个按钮
        // 所有图层 → 锁定(lock)
        // 原图层(0号)也显示锁定图标(默认不锁定, 可手动锁定保护)
        {
            float propBtnGap=2.f;
            ImVec2 propBtnTL={visBtnBR.x+propBtnGap, visBtnTL.y};
            ImVec2 propBtnBR={propBtnTL.x+statusBtnSize, visBtnBR.y};
            bool propHover = ImGui::IsMouseHoveringRect(propBtnTL,propBtnBR);
            // 锁定按钮 (所有图层统一)
            bool isLocked=layer->locked;
            ImU32 propCol = isLocked ? eLockYellow(255) :
                            (propHover?eIcHi(255):eIc(255));
            if(propHover)wdl->AddRectFilled(propBtnTL,propBtnBR,eHov(180),3.f);
            if(isLocked)wdl->AddRectFilled(propBtnTL,propBtnBR,mpFrameBg(180),3.f);
            drawIcon(wdl,isLocked?EDI_Lock:EDI_Unlock,
                {(propBtnTL.x+propBtnBR.x)*0.5f,(propBtnTL.y+propBtnBR.y)*0.5f},
                statusBtnSize*0.72f,propCol);
            if(propHover)uiTip("%s",isLocked?_("锁定"):_("未锁定"));
            // 锁定点击已由延迟点击机制统一处理 (见 release 分发, kind=2)
        }
        // 链接图标: 行右端, 点击=图层多选(同Ctrl点选; 锁定层同样显示/可点)
        // 上方椭圆开口(未选中)/闭合(已选中)
        bool lnkHover=ImGui::IsMouseHoveringRect(_lnkTL,_lnkBR);
        bool lnkSel=isSel;
        ImU32 lnkCol=lnkSel?eInfoBlue(255):(lnkHover?eIcHi(255):eIc(255));
        if(lnkHover)wdl->AddRectFilled(_lnkTL,_lnkBR,eHov(180),3.f);
        if(lnkSel)wdl->AddRectFilled(_lnkTL,_lnkBR,eSel(180),3.f);
        drawIcon(wdl,lnkSel?EDI_LinkOn:EDI_LinkOff,
            {(_lnkTL.x+_lnkBR.x)*0.5f,(_lnkTL.y+_lnkBR.y)*0.5f},
            statusBtnSize*0.6f,lnkCol); 
        if(lnkHover)uiTip("%s",_("点击多选图层 (同Ctrl点选)"));
        // 链接点击已由延迟点击机制统一处理 (见 release 分发, kind=4)
        // 动画帧开关 (动画模式): 缩略图左侧, 开启=当前图层为动画帧
        // 多选时统一切换所有选中图层
        if(ctx.animMode){
            bool afHover = ImGui::IsMouseHoveringRect(_afTL,_afBR);
            bool isAF=layer->isAnimationFrame;
            ImU32 afCol = isAF ? eInfoBlue(255) :
                          (afHover?eIcHi(255):eIc(255));
            if(afHover)wdl->AddRectFilled(_afTL,_afBR,eHov(180),3.f);
            if(isAF)wdl->AddRectFilled(_afTL,_afBR,eSel(180),3.f);
            drawIcon(wdl,EDI_AnimFrame,
                {(_afTL.x+_afBR.x)*0.5f,(_afTL.y+_afBR.y)*0.5f},
                statusBtnSize*0.72f,afCol);
            if(afHover)uiTip("%s",isAF?_("动画帧"):_("非动画帧"));
            // 动画帧点击已由延迟点击机制统一处理 (见 release 分发, kind=3)
        }
        // (#14960 规则5·惰性资源) 非当前显示页图层不为其上传像素/光栅化画布矢量RT:
        // 逐行缩略图若全层 ensure → 页数×画布纹理常驻(实测145层=292张/592MB),
        // 该页成为显示页时按需幂等重建
        const bool offPage = ctx.pageMode() && !layerOnDisplayPage(ctx, layer.get());
        if(layer->texDirty&&!offPage)layer->uploadTexture();
        // (#2750) 蒙版层缩略图=完整RGBA像素纹理; 仅线框图层用mask纹理
        uint32_t thumbTex = offPage ? 0 : layer->texHandle;
        // (#14078-8) 矢量图线框图层缩略图按矢量图渲染
        if(!offPage && layer->isCurveLayer && layer->isVectorLayer)
            thumbTex = ensureLayerVectorTexture(*layer, ctx.canvasW, ctx.canvasH);
        if(!thumbTex && layer->isCurveLayer && !offPage)
            thumbTex = layer->maskTexHandle;
        ImTextureID tid=toImTex(thumbTex);
        bool isDark=false;
        if(i==0){
            // 缓存isDark计算, 避免每帧扫描所有像素
            static bool s_isDarkCached=false;
            static bool s_isDarkValid=false;
            if(layer->texDirty)s_isDarkValid=false;
            if(!s_isDarkValid){
                long long sum=0;long long cnt=0;
                for(size_t pi=0;pi<layer->pixels.size();pi+=4){
                    if(layer->pixels[pi+3]>0){
                        sum+=(layer->pixels[pi]+layer->pixels[pi+1]+layer->pixels[pi+2])/3;
                        cnt++;
                    }
                }
                s_isDarkCached=(cnt>0&&sum/cnt<38);
                s_isDarkValid=true;
            }
            isDark=s_isDarkCached;
        }
        // 缩略图位置: 跳过可见性按钮 + 属性按钮(所有图层含0号都预留, 否则缩略图会覆盖锁定图标)
        float thumbStartX = rowStart.x+statusBtnSize+2;
        thumbStartX += statusBtnSize+2; // 属性按钮占位
        if(ctx.animMode) thumbStartX += statusBtnSize+2; // 动画帧按钮占位
        ImVec2 thumbTL={thumbStartX,rowStart.y};
        ImVec2 thumbBR={thumbTL.x+thumbSize,thumbTL.y+thumbSize};
        // 棋盘格透明背景 — (#2862) 与图片显示区同款标准棋盘格(共用helper)
        drawColorCheckerUnder(wdl,thumbTL,thumbBR);
        // (#2957) 缩略图跟随画布旋转/翻转(与主画面同显示链, 数据不动)
        // (#2974) 保原图纵横比(风主令): 层纹理尺寸=层w/h
        if(tid) edDrawThumbOrient(wdl, tid, thumbTL, thumbBR, ctx,
                                   (float)layer->w, (float)layer->h);
        else if(offPage) {
            // 非显示页占位: 无内容纹理(未光栅化), 标页号
            // (#15074) 层名前缀=ordinal 口径(显示序), 与内部 page id 错位 —
            // 优先层名前缀(ordinal), 无前缀才兜底 id 口径
            int fn = layerPageFromName(layer->name);
            std::string ph = fn >= 0 ? ("P" + std::to_string(fn + 1))
                                     : layerPagePrefix(layer->page);
            wdl->AddRectFilled(thumbTL,thumbBR,IM_COL32(120,120,130,45),2.f);
            wdl->AddText({thumbTL.x+4,thumbTL.y+thumbSize*0.5f-7},IM_COL32(205,205,215,190),
                         ph.c_str());
        }
        if(isDark){
            wdl->AddRect(thumbTL,thumbBR,IM_COL32(120,120,130,255),0,1.5f,0);
        }
        // 擦除mask: 简化为单个半透明矩形覆盖
        if(layer->hasEraseMask()){
            wdl->AddRectFilled(thumbTL,thumbBR,IM_COL32(180,130,220,60));
        }

        // 图层名称: (#2757/#13503) 最多显示12个字符(超长截断补省略号), 完整名见行内改名输入框(#15194删行tooltip)
        // (#2989/#15200) 在此之上再按名区可用宽二次截断 → 永不覆盖行右端链接(多选)图标
        // (#2791/#13681) 行内改名: 编辑中本行的名字文本直接变输入框(菜单/F2触发)
        float textX=thumbBR.x+4;
        bool renamingRow = (s_renameLayerIdx==i&&layer);
        if(renamingRow){
            ImVec2 cur=ImGui::GetCursorPos();   // 备份行布局光标(InputText手动定位)
            float ih=ImGui::GetFrameHeight();
            ImGui::SetCursorScreenPos({textX,rowStart.y+(thumbSize-ih)*0.5f});
            // (#2989/#15200) 输入框宽=名区可用宽(链接图标左缘-文字起点-间隙):
            // 旧口径 GetContentRegionAvail() 在整行 InvisibleButton 之后≈0 → 恒退化
            // 到最小 60px，长名无法编辑；且不预留链接位时输入框同样盖住链条图标
            ImGui::SetNextItemWidth(std::max(uiPx(60.f),_lnkTL.x-textX-uiPx(6)));
            if(s_renameJustStarted)ImGui::SetKeyboardFocusHere(0); // 首帧自动聚焦
            bool entered=ImGui::InputText("##layerRenameInline",s_renameBuf,
                sizeof(s_renameBuf),
                ImGuiInputTextFlags_EnterReturnsTrue|ImGuiInputTextFlags_AutoSelectAll);
            bool esc=ImGui::IsItemFocused()&&ImGui::IsKeyPressed(ImGuiKey_Escape,false);
            // Enter=确定; Esc=取消; 失焦(点击别处)=确定
            if(entered||esc||ImGui::IsItemDeactivated()){
                if(!esc)layerRenameCommit(ctx,layer.get(),i);
                s_renameLayerIdx=-1;
            }
            s_renameJustStarted=false;
            ImGui::SetCursorPos(cur);           // 恢复行布局光标
        }else{
            // (#2944/#14960) 页归属显示: 层名未带页前缀时显示侧前置 "P{n+1} "
            // (不改数据名 — 手动改名保持用户文本, 页 id 仍可见)
            // (#15074) 判定改"带任意页前缀即不再前置": 层名前缀=ordinal(显示序,
            // #15040), 与内部 page id 天然错位(插入页/大页数文档 fromName(page)
            // 恒 false) — 旧判定会再前置 id 前缀造成双前缀显示"P56 P57 文本"
            std::string showName = (layer->page >= 0 && layerPageFromName(layer->name) < 0)
                ? layerPagePrefix(layer->page) + layer->name : layer->name;
            std::string dispName=layerNameDisplay(showName);
            // (#2989/#15200) 名区二次自适应截断: 可用宽=链接图标左缘-文字起点-间隙,
            // 超宽按码点截断补省略号 → 长名(缩进子层/带页前缀/面板被上限压缩)不再
            // 覆盖行右端链条(多选)图标
            // (#3038) 加密锁定层(🔒无像素)前置"密"标记, 名字起点后移
            float textY=rowStart.y+(thumbSize-ImGui::GetTextLineHeight())*0.5f;
            float nameX=textX;
            if (layer->cryptoLocked) {
                const char* mark=_("密");
                wdl->AddText(nullptr,0,{textX,textY},IM_COL32(240,190,110,255),mark);
                nameX=textX+ImGui::CalcTextSize(mark).x+uiPx(4);
            }
            dispName=layerNameFitWidth(dispName,_lnkTL.x-nameX-uiPx(6));
            const char* nameBuf=dispName.c_str();
            wdl->AddText(nullptr,0,{nameX,textY},isSel?mpTextHi(255):mpText(255),nameBuf);
        }
        // (#15194风主令) 图层行主体不再显示行级 hover 提示(完整层名 tooltip 已删);
        // 保留行内图标按钮(眼睛/锁定/动画帧/链接)各自的 hover 提示

        // 推进光标到下一行
        ImGui::Dummy(ImVec2(0,0)); // 已经被InvisibleButton推进了
        ImGui::PopID();
    };
    // (#15076-2) 渲染序列: 页面结构工程=页行+展开页层行穿插(页组从顶到底);
    // 普通工程=全层循环(从顶到底)。展开集=数据计算(2)每帧重算(可见/选中/显示页)
    ctx.pageThumbWant.clear();   // (#15136) 页缩略图需求集每帧重建(视口内页行登记)
    ctx.frameThumbWant.clear();  // (#2974) 帧缩略图需求集同(组行渲染统一共用登记)
    // (#15140) 组行聚合预计算(页/帧共用, O(1)查读): 一次遍历按组键(grpKeyOf)聚合。
    // (#15184) 组可见=组级 groupHidden(不再聚合层 visible); anyVis 已删
    struct GroupAgg{bool anyLocked=false;int nLayers=0;int selCnt=0;};
    std::map<int,GroupAgg> groupAgg;
    for(int k=0;k<(int)ctx.layers.size();k++){
        Layer*pl=ctx.layers[k]?ctx.layers[k].get():nullptr;
        if(!pl)continue;
        const int g=grpKeyOf(ctx,*pl);
        if(g<0)continue;
        GroupAgg&a=groupAgg[g];
        a.nLayers++;
        if(pl->locked)a.anyLocked=true;
        if(ctx.isLayerSelected(k))a.selCnt++;
    }
    // (#15140) 页名预计算(页模式标题查表兜底; 帧模式标题="帧 N"不读本表)
    std::map<int,std::string> pageLabelAgg;
    for(int k=0;k<(int)ctx.layers.size();k++){
        Layer*pl=ctx.layers[k]?ctx.layers[k].get():nullptr;
        if(!pl)continue;
        const int lp=pl->page>=0?pl->page:ctx.pdfEditPage;
        if(lp<0||pageLabelAgg.count(lp))continue;
        int np=layerPageFromName(pl->name);
        if(np>=0)pageLabelAgg[lp]="P"+std::to_string(np+1);
    }
    const int grpKind=ctx.animMode?2:1;   // s_ldKind 登记值(图层0/页行1/帧行2, RPC与拖动定位共用)
    // (#2974风主令#15170/#15171/#15172) 组行渲染统一: "帧图层=页面图层改名"——
    // 页工程组行与动画帧组行共用同一渲染体(原页行机制), 差异仅组键语义(grpKeyOf)、
    // 缩略图源(pageThumbs/frameThumbs)、标题文案(P n/帧 N)、kind登记值、拖动目标。
    // 点击锁存→统一-2分发; 展开集s_pageExpanded; 自动独显联动同块。
    auto renderGroupRow=[&](int pg,int ord){
        ImVec2 rowStart=ImGui::GetCursorScreenPos();
        ImGui::PushID(pg*7919+(ctx.animMode?2000000:1000000));   // 组行独立ID空间(不与图层行冲突)
        float contentW=ImGui::GetContentRegionAvail().x;
        // (#15136) 视口内组行才登记缩略图需求(懒提取防后台几十秒队列)
        ctx.animMode?ctx.frameThumbWant.insert(pg):ctx.pageThumbWant.insert(pg);
        ImGui::InvisibleButton("##groupRow",ImVec2(contentW,pageRowH));
        bool rowHover=ImGui::IsItemHovered();
        bool rowClicked=ImGui::IsItemClicked();
        // 按钮区域(图层行同款公式): [眼睛][锁定] [缩略图] [组名] ... [链接]
        float visBtnOffset2=(thumbSize-statusBtnSize)*0.5f;
        ImVec2 _visTL={rowStart.x, rowStart.y+visBtnOffset2};
        ImVec2 _visBR={rowStart.x+statusBtnSize, rowStart.y+visBtnOffset2+statusBtnSize};
        ImVec2 _propTL={_visBR.x+2.f, _visTL.y};
        ImVec2 _propBR={_propTL.x+statusBtnSize, _visBR.y};
        ImVec2 _lnkTL={rowStart.x+contentW-statusBtnSize, rowStart.y+visBtnOffset2};
        ImVec2 _lnkBR={rowStart.x+contentW, rowStart.y+visBtnOffset2+statusBtnSize};
        const ImVec2&mp=ImGui::GetIO().MousePos;
        bool onVis=mp.x>=_visTL.x&&mp.x<=_visBR.x&&mp.y>=_visTL.y&&mp.y<=_visBR.y;
        bool onProp=mp.x>=_propTL.x&&mp.x<=_propBR.x&&mp.y>=_propTL.y&&mp.y<=_propBR.y;
        bool onLnk=mp.x>=_lnkTL.x&&mp.x<=_lnkBR.x&&mp.y>=_lnkTL.y&&mp.y<=_lnkBR.y;
        // 触摸手势锁存(点击延迟到释放帧执行, 滚动手势吞掉)
        if(rowClicked&&!s_lst.pressed){
            s_lst.pressed=true;
            s_lst.active=false;
            s_lst.pressX=mp.x;s_lst.pressY=mp.y;
            s_lst.pressT=ImGui::GetTime();
            s_lst.pressScroll=lw->Scroll.y;
            s_lst.hist.clear();
            s_lstRowArmed=false;
            s_lst.dragFrom=-1;   // (#15094-4) 组行不可作为图层拖动源
            s_lst.dragPg=-1;     // 点击锁存时按 kind 决定组拖动源
            s_lstFlingVel=0.f;
        }
        if(rowClicked&&s_lst.clickRow<0){
            s_lst.clickRow=-2;   // 组行标记(页/帧统一, 分发共用块); kind同款(1眼/2锁/4链接/0主体)
            s_lst.clickKind=onVis?1:(onProp?2:(onLnk?4:0));
            s_lst.clickPage=pg;
            s_lst.clickCtrl=ImGui::GetIO().KeyCtrl;
            s_lst.clickShift=ImGui::GetIO().KeyShift;
            // (#15099-3/#2974) 组行主体=整组拖动源(页组段交换=movePage, 帧组=moveFrame;
            // 图标按钮不行; 空组无内容不可拖)
            const int nGrp=groupAgg.count(pg)?groupAgg[pg].nLayers:0;
            s_lst.dragPg=(s_lst.clickKind==0&&nGrp>0&&(ctx.animMode||ldPageIdxOf(ctx,pg,true)>=0))?pg:-1;
            dbgPrint("[editor#15078] 组行点击锁存 g=%d kind=%d ctrl=%d shift=%d pressed=%d\n",
                     pg,s_lst.clickKind,(int)s_lst.clickCtrl,(int)s_lst.clickShift,(int)s_lst.pressed);
        }
        // (#15099-2) 统一行: 组行 kind=grpKind/ref=组id(槽位折算/组拖动边界用)
        s_ldTop.push_back(rowStart.y);
        s_ldBot.push_back(rowStart.y+pageRowH);
        s_ldKind.push_back(grpKind);
        s_ldRef.push_back(pg);
        if(s_ldTop.size()==1){s_panelDbg.rowLeft=rowStart.x;   // 行起点X(图标按钮命中用)
                               s_panelDbg.rowRight=rowStart.x+contentW;}
        ImDrawList*wdl=ImGui::GetWindowDrawList();
        const auto aggIt=groupAgg.find(pg);
        const bool anyLocked=aggIt!=groupAgg.end()&&aggIt->second.anyLocked;
        const int nGroupLayers=aggIt!=groupAgg.end()?aggIt->second.nLayers:0;
        const int selCnt=aggIt!=groupAgg.end()?aggIt->second.selCnt:0;
        // (#15087风主令) 组行"选中态"=该组被整组选中(全部内部层都在选中集:
        // 点组行递归全选/#15078, Ctrl多选组各自整组选, 先选组不被后选组吞掉)。
        // 点击组内单个子图层→选中集只含该子层(selCnt<nGroupLayers)→组选中态
        // 取消; 显示组由 isCur 高亮单独标识, 不占用选中态。淡蓝底。
        const bool grpSel=(nGroupLayers>0&&selCnt==nGroupLayers);
        const bool isCur=ctx.animMode?(pg==ctx.animFrameCur):(pg==curPage);
        wdl->AddRectFilled(rowStart,{rowStart.x+contentW,rowStart.y+pageRowH},
                           eInfoBlue(grpSel?46:(isCur?40:32)),3.f);
        if(grpSel)
            wdl->AddRect(rowStart-ImVec2(2,1),{rowStart.x+contentW+2,rowStart.y+pageRowH+1},
                IM_COL32(80,150,255,200),3.f,2.f,0);
        else if(isCur)
            wdl->AddRect(rowStart-ImVec2(2,1),{rowStart.x+contentW+2,rowStart.y+pageRowH+1},
                IM_COL32(120,190,255,170),3.f,1.f,0);
        else if(rowHover)
            wdl->AddRect(rowStart-ImVec2(2,1),{rowStart.x+contentW+2,rowStart.y+pageRowH+1},
                IM_COL32(60,60,70,120),3.f,1.f,0);
        // [眼睛] (#15184风主令) 组级可见标记: 图标态=组显示(groupHidden 外)而非
        // 组内层 visible 聚合 — 点击只切组级集合, 子层 visible 独立不受影响
        {
            bool visHover=rowHover&&onVis;
            ImU32 visCol=visHover?eIcHi(255):eIc(255);
            if(visHover)wdl->AddRectFilled(_visTL,_visBR,eHov(180),3.f);
            const bool grpShown=ctx.groupHidden.count(pg)==0;
            drawIcon(wdl,grpShown?EDI_Visible:EDI_Hidden,
                {(_visTL.x+_visBR.x)*0.5f,(_visTL.y+_visBR.y)*0.5f},statusBtnSize*0.72f,visCol);
        }
        // [锁定] 图层行同款属性按钮位 → 点击=整组锁定切换
        {
            bool propHover=rowHover&&onProp;
            ImU32 propCol=anyLocked?eLockYellow(255):(propHover?eIcHi(255):eIc(255));
            if(propHover)wdl->AddRectFilled(_propTL,_propBR,eHov(180),3.f);
            if(anyLocked)wdl->AddRectFilled(_propTL,_propBR,mpFrameBg(180),3.f);
            drawIcon(wdl,anyLocked?EDI_Lock:EDI_Unlock,
                {(_propTL.x+_propBR.x)*0.5f,(_propTL.y+_propBR.y)*0.5f},
                statusBtnSize*0.72f,propCol);
        }
        // 组缩略图(图层行同款缩略图位): 页=整页合成 / 帧=帧组画面合成(#2974);
        // 未就绪 → 组内可见层tex实时兜底(页/帧同等, #15159-3: 普通工程页缩略图无
        // PDF源提取管线, 兜底=页面图层缩略图不消失) → 编号占位。
        // (#2957/#2974) 跟随画布旋转/翻转 + 保原图纵横比(风主令)。
        {
            float thumbStartX=rowStart.x+statusBtnSize+2;
            thumbStartX+=statusBtnSize+2;   // 属性按钮占位(同图层行)
            ImVec2 thumbTL={thumbStartX,rowStart.y};
            ImVec2 thumbBR={thumbTL.x+thumbSize,thumbTL.y+thumbSize};
            drawColorCheckerUnder(wdl,thumbTL,thumbBR);
            uint32_t ptex=0; float tw=0.f,thh=0.f;   // 缩略图源尺寸(保纵横比)
            if(ctx.animMode){
                auto it=ctx.frameThumbs.find(pg);
                if(it!=ctx.frameThumbs.end()){ptex=it->second.tex;tw=(float)it->second.w;thh=(float)it->second.h;}
            } else {
                auto it=ctx.pageThumbs.find(pg);
                if(it!=ctx.pageThumbs.end()){ptex=it->second.tex;tw=(float)it->second.w;thh=(float)it->second.h;}
            }
            if(!ptex){   // 组缩略图未就绪=组内可见层tex(实时兜底, 页/帧同款)
                for(int k=(int)ctx.layers.size()-1;k>=0;k--){
                    const Layer*pl=ctx.layers[k].get();
                    if(!pl||grpKeyOf(ctx,*pl)!=pg||!pl->visible||!pl->texHandle)continue;
                    ptex=pl->texHandle;tw=(float)pl->w;thh=(float)pl->h;break;
                }
            }
            if(ptex){
                edDrawThumbOrient(wdl,toImTex(ptex),thumbTL,thumbBR,ctx,tw,thh);
            }else{
                wdl->AddRectFilled(thumbTL,thumbBR,IM_COL32(120,120,130,45),2.f);
                char pbuf[16];
                if(ctx.animMode) snprintf(pbuf,sizeof pbuf,"%d",pg+1);
                else {
                    // (#15109) PDF 真实页兜底=真实页号(与层名前缀同口径, 不随显示序漂移)
                    const int lbl=(pg>=0&&pg<ctx.pdfSourcePages)?pg+1:ord;
                    snprintf(pbuf,sizeof pbuf,"P%d",lbl);
                }
                wdl->AddText({thumbTL.x+4,thumbTL.y+thumbSize*0.5f-7},
                             IM_COL32(205,205,215,190),pbuf);
            }
        }
        // 组名(图层行同款名区, 无折叠三角箭头): 页=层名P前缀口径(#15140查表, 兜底显示序),
        // 帧="帧 N (n)" — 同一坐标/高亮规则(isCur), 仅文案随模式(#15172改名语义)
        {
            float textX=rowStart.x+statusBtnSize+2+statusBtnSize+2+thumbSize+4;
            std::string label;
            if(ctx.animMode){
                label=_("帧 ")+std::to_string(pg+1);
                if(nGroupLayers>0)label+=" ("+std::to_string(nGroupLayers)+")";
            } else {
                auto lblIt=pageLabelAgg.find(pg);
                if(lblIt!=pageLabelAgg.end())label=lblIt->second;
                // (#15109) 无层页兜底: PDF 真实页=真实页号; 其余(普通工程/插入页)=显示序
                if(label.empty())label="P"+std::to_string((pg>=0&&pg<ctx.pdfSourcePages)?pg+1:ord);
            }
            // (#2989/#15200) 组名同款名区自适应截断: 可用宽=链接图标左缘-文字起点-间隙
            label=layerNameFitWidth(label,_lnkTL.x-textX-uiPx(6));
            float textY=rowStart.y+(thumbSize-ImGui::GetTextLineHeight())*0.5f;
            wdl->AddText(nullptr,0,{textX,textY},
                         isCur?mpTextHi(255):mpText(255),label.c_str());
        }
        // [链接] 图层行同款右端按钮 → 点击=整组多选toggle(批量操作)
        {
            bool lnkHover=rowHover&&onLnk;
            bool lnkSel=nGroupLayers>0&&selCnt==nGroupLayers;
            ImU32 lnkCol=lnkSel?eInfoBlue(255):(lnkHover?eIcHi(255):eIc(255));
            if(lnkHover)wdl->AddRectFilled(_lnkTL,_lnkBR,eHov(180),3.f);
            if(lnkSel)wdl->AddRectFilled(_lnkTL,_lnkBR,eSel(180),3.f);
            drawIcon(wdl,lnkSel?EDI_LinkOn:EDI_LinkOff,
                {(_lnkTL.x+_lnkBR.x)*0.5f,(_lnkTL.y+_lnkBR.y)*0.5f},
                statusBtnSize*0.6f,lnkCol);
        }
        // (#15194风主令) 组行(页/帧)主体同样不再有行级 hover 提示(与图层行一致)
        ImGui::Dummy(ImVec2(0,0));   // 净效果: 组行后再追加一行间距(ItemSize)
        ImGui::PopID();
    };
    // (#15140/#2973) 视口外组行跳过构建/绘制(槽位仍登记供拖动命中/失焦居中,
    // 光标快进量=InvisibleButton+Dummy净推进=pageRowH+2*ItemSpacing.y; 页/帧共用)
    auto emitGroupRow=[&](int g,int ord){
        ImVec2 rowStart=ImGui::GetCursorScreenPos();
        if(ImGui::IsRectVisible(rowStart,{rowStart.x+8.f,rowStart.y+pageRowH})){
            renderGroupRow(g,ord);
            return;
        }
        s_ldKind.push_back(grpKind);
        s_ldRef.push_back(g);
        s_ldTop.push_back(rowStart.y);
        s_ldBot.push_back(rowStart.y+pageRowH);
        ImGui::SetCursorScreenPos({rowStart.x,
            rowStart.y+pageRowH+2.f*ImGui::GetStyle().ItemSpacing.y});
    };
    // (#2974风主令) 组内层行渲染共用(页/帧同一实现): 展开组的层行紧跟组行下方
    // (栈序顶→底, 缩进20px, 逐行自裁剪快进 — #15076-2/#2973 页行机制)
    auto renderGroupChildren=[&](int g){
        if(s_pageExpanded.count(g)==0)return;
        const float rowIndent=uiPx(20);
        const float lrH=thumbSize+4;
        for(int i=(int)ctx.layers.size()-1;i>=0;i--){
            const Layer*rl=ctx.layers[i].get();
            if(!rl||grpKeyOf(ctx,*rl)!=g)continue;
            // (#15140) 视口外层行跳过构建/绘制(快进量=renderLayerRow净推进 #2973)
            ImVec2 c=ImGui::GetCursorScreenPos();
            if(!ImGui::IsRectVisible(c,{c.x+8.f,c.y+lrH})){
                ImGui::SetCursorScreenPos({c.x,c.y+lrH+ImGui::GetStyle().ItemSpacing.y});
                continue;
            }
            ImGui::SetCursorPosX(ImGui::GetCursorPosX()+rowIndent);
            renderLayerRow(i);
        }
    };
    if(ctx.hasPageStructure()){
        for(int pg:pages){
            ++pageOrd;
            emitGroupRow(pg,pageOrd);
            renderGroupChildren(pg);
        }
    } else if(ctx.animMode && ctx.animFrameCount() > 0) {
        // (#2974) 帧组行栈序扫描(顶→底): 组行在该组最顶层首次出现位置输出;
        // 公共背景层(frame<0)按栈序穿插独立行(与页循环共用渲染体)。
        std::set<int> frameEmitted;
        for(int i=(int)ctx.layers.size()-1;i>=0;i--){
            Layer*fl=ctx.layers[i]?ctx.layers[i].get():nullptr;
            if(!fl)continue;
            if(fl->frame<0){ renderLayerRow(i); continue; }
            if(frameEmitted.count(fl->frame))continue;
            frameEmitted.insert(fl->frame);
            ++pageOrd;
            emitGroupRow(fl->frame,pageOrd);
            renderGroupChildren(fl->frame);
        }
    } else {
        for(int i=(int)ctx.layers.size()-1;i>=0;i--)renderLayerRow(i);
    }

    // (#15094-6/#15109) 居中请求: 目标层行本帧未渲染(页折叠/懒加载无行)→退化居中到
    // 该层所在页行(页行恒渲染), 再无可定位则放弃(不悬挂到将来)
    if(s_centerSelIdx>=0&&
       std::find(s_ldDisp.begin(),s_ldDisp.end(),s_centerSelIdx)==s_ldDisp.end()){
        const int tp=ldLayerPageOf(ctx,s_centerSelIdx);
        int hit=-1;
        if(tp>=0)for(int k=0;k<(int)s_ldKind.size();k++)
            if(s_ldKind[k]==1&&s_ldRef[k]==tp){hit=k;break;}
        if(hit>=0){
            const float visH=std::max(1.f,lw->Size.y);
            const float cY=s_ldTop[hit]-lw->Pos.y+lw->Scroll.y+(s_ldBot[hit]-s_ldTop[hit])*0.5f;
            ImGui::SetScrollY(lw,std::clamp(cY-visH*0.5f,0.f,lw->ScrollMax.y));
            dbgPrint("[editor#15094] 失焦居中退化到页行 pg=%d scroll=%.0f\n",tp,
                     std::clamp(cY-visH*0.5f,0.f,lw->ScrollMax.y));
        }
        s_centerSelIdx=-1;
    }

    // ── 棋盘格背景伪图层行 (在最底部, 带可见性按钮) ──
    // 可见性按钮外区域鼠标透穿(用Dummy代替InvisibleButton)
    {
        float thumbSize=36;
        float statusBtnSize=24.f;
        float rowH=thumbSize+4;
        float contentW=ImGui::GetContentRegionAvail().x;
        ImVec2 rowStart=ImGui::GetCursorScreenPos();
        ImDrawList*wdl=ImGui::GetWindowDrawList();
        // 可见性按钮区域
        float visBtnOffset=(thumbSize-statusBtnSize)*0.5f;
        ImVec2 visBtnTL={rowStart.x, rowStart.y+visBtnOffset};
        ImVec2 visBtnBR={rowStart.x+statusBtnSize, rowStart.y+visBtnOffset+statusBtnSize};
        bool visHover = ImGui::IsMouseHoveringRect(visBtnTL,visBtnBR);
        // 可见性按钮用InvisibleButton
        ImGui::SetCursorScreenPos(visBtnTL);
        ImGui::InvisibleButton("##chkvis",ImVec2(statusBtnSize,statusBtnSize));
        bool visClick=ImGui::IsItemClicked();
        // Dummy占位整行(不捕获鼠标, 鼠标透穿给面板)
        ImGui::SetCursorScreenPos(rowStart);
        ImGui::Dummy(ImVec2(contentW,rowH));
        EdIcon visIcon=ctx.showCheckerBg?EDI_Visible:EDI_Hidden;
        ImU32 visCol=visHover?eIcHi(255):eIc(255);
        if(visHover)wdl->AddRectFilled(visBtnTL,visBtnBR,eHov(180),3.f);
        drawIcon(wdl,visIcon,{(visBtnTL.x+visBtnBR.x)*0.5f,(visBtnTL.y+visBtnBR.y)*0.5f},statusBtnSize*0.72f,visCol);
        if(visClick){ctx.showCheckerBg=!ctx.showCheckerBg;ctx.markDirty();}
        if(visHover)uiTip("%s",ctx.showCheckerBg?_("可见"):_("隐藏"));
         // 棋盘格缩略图 — (#2862) 与图片显示区同款标准棋盘格(共用helper)
         ImVec2 thumbTL={rowStart.x+statusBtnSize+2,rowStart.y};
         ImVec2 thumbBR={thumbTL.x+thumbSize,thumbTL.y+thumbSize};
         drawColorCheckerUnder(wdl,thumbTL,thumbBR);
        // 名称
        float textX=thumbBR.x+4;
        float textY=rowStart.y+(thumbSize-ImGui::GetTextLineHeight())*0.5f;
        wdl->AddText(nullptr,0,{textX,textY},mpText(255),_("背景")); // 主题派生
        if(visHover)uiTip("%s",ctx.showCheckerBg?_("可见"):_("隐藏"));
        ImGui::Dummy(ImVec2(0,0));
    }
    // ── (#15094-4/#15099) 长按拖动的目标位置指示线(橙色高亮, 含首尾) ──
    // 槽位=指示线上方的行数(统一行=图层行+页行): 鼠标落在某行上半→该行顶边,
    // 下半→该行底边; 列表首行上方/末行下方→首前/尾后。
    if((s_lst.dragMode||s_lst.pgDrag)&&!s_ldTop.empty()){
        const ImVec2& mp=ImGui::GetIO().MousePos;
        const int n=(int)s_ldTop.size();
        int slot=n; float lineY=s_ldBot[n-1];
        if(mp.y<s_ldTop[0]){ slot=0; lineY=s_ldTop[0]; }
        else{
            for(int k=0;k<n;k++){
                if(mp.y<s_ldTop[k]){ slot=k; lineY=s_ldTop[k]; break; }
                if(mp.y<=s_ldBot[k]){
                    if(mp.y<(s_ldTop[k]+s_ldBot[k])*0.5f){ slot=k; lineY=s_ldTop[k]; }
                    else { slot=k+1; lineY=s_ldBot[k]; }
                    break;
                }
            }
        }
        s_ldSlot=slot; s_ldLineY=lineY;
        if(s_lst.pgDrag){
            // (#15099-3/#15099-2/#2974) 整组拖动(页/帧共用): 有效边界=组行顶边(其组上方)
            // +列表末行底边, 就近吸附。自身边界(no-op位置)同样画线 — 上/下方临近
            // 恒有线(释放时 ldMoveGroupSegment 判定 no-op 不动作), 视觉连续。
            s_ldTo=-1; s_ldPage=-1; s_ldGrpFrame=false; s_ldPgB=-2;
            const int page=s_lst.dragPg;
            int lo=1<<30,hi=-(1<<30);
            if(page>=0){
                for(int i=0;i<(int)ctx.layers.size();i++){
                    Layer*l=ctx.layers[i].get();
                    if(!l)continue;
                    if(grpKeyOf(ctx,*l)!=page)continue;
                    lo=std::min(lo,i); hi=std::max(hi,i);
                }
            }
            float best=1e30f;
            for(int k=0;k<n;k++){
                if(s_ldKind[k]!=1&&s_ldKind[k]!=2)continue;   // 组行候选(页1/帧2)
                const int lo=ldPageIdxOf(ctx,s_ldRef[k],false);   // grpKeyOf 已统一(页/帧共用)
                // (#15106-3/#15109) 无层页行同样参与(其行位置=下方首个有层组边界),
                // 折叠/展开组均有候选 → 就近吸附不再"临近不显示"; b=线在k行顶边
                // =插到k组之上=k组最低索引(原先用最高索引+1 偏一整个页组)
                const int b=(lo>=0)?lo:ldBoundaryBelowOrig(ctx,k);
                const float d=fabsf(mp.y-s_ldTop[k]);
                if(d<best){best=d;s_ldLineY=s_ldTop[k];s_ldPgB=b;}
            }
            if(page>=0){
                // (#15109) 列表末行底边=组落到列表末尾(最高栈索引) → b=-1(原0=置顶)
                const float d=fabsf(mp.y-s_ldBot[n-1]);
                if(d<best){best=d;s_ldLineY=s_ldBot[n-1];s_ldPgB=-1;}
            }
        } else {
            // (#15099-2/#15442 S6) 统一行槽位 → 目标栈索引+显式目标组键(组行/邻层折算)
            s_ldPgB=-2;
            s_ldTo=ldSlotToTarget(ctx,slot,s_lst.dragFrom,s_ldPage,s_ldGrpFrame);
            if(s_lst.dragFrom<0)s_ldTo=-1;
            if(s_ldTo<0){s_ldPage=-1;s_ldGrpFrame=false;}
        }
        s_panelDbg.slot=s_ldSlot; s_panelDbg.to=s_ldTo;
        s_panelDbg.page=s_ldPage; s_panelDbg.pgB=s_ldPgB;
        s_panelDbg.grpFrame=s_ldGrpFrame;
        lineY=s_ldLineY;
        if(s_lst.pgDrag&&s_ldPgB==-2){  // 页拖动无有效边界(悬停自身组) → 不画线
        } else {
        const float pad=ImGui::GetStyle().WindowPadding.x;
        const float x0=lw->Pos.x+pad, x1=lw->Pos.x+lw->Size.x-pad;
        ImDrawList*dl=ImGui::GetWindowDrawList();
        dl->AddLine({x0,lineY},{x1,lineY},IM_COL32(255,152,0,90),uiPx(9)); // 光晕
        dl->AddLine({x0,lineY},{x1,lineY},kDropIndCol,uiPx(3));            // 主线
        const float tri=uiPx(5);
        dl->AddTriangleFilled({x0,lineY-tri},{x0,lineY+tri},{x0+tri*2,lineY},kDropIndCol);
        dl->AddTriangleFilled({x1,lineY-tri},{x1,lineY+tri},{x1-tri*2,lineY},kDropIndCol);
        }
    } else if(!s_lst.pressed){ s_ldSlot=-1; s_ldLineY=-1e9f; s_ldTo=-1; s_ldPage=-1; s_ldGrpFrame=false; s_ldPgB=-2;
                               s_panelDbg.slot=-1; s_panelDbg.to=-1;
                               s_panelDbg.page=-1; s_panelDbg.pgB=-2; s_panelDbg.grpFrame=false; }
    // (#15094) 自动化快照: 列表可视高度与滚动位置(供验收断言居中/手势滚动)
    s_panelDbg.listH=lw->Size.y;
    s_panelDbg.listTop=lw->Pos.y;
    s_panelDbg.scrollY=lw->Scroll.y;
    s_panelDbg.scrollMax=lw->ScrollMax.y;
    // 行几何(前两个图层行顶边/行高/行顶间距 — 统一行含页行高不同)与显示序
    // + 统一行全量快照(rowKind/rowRef/rowTop/rowBot: 自动化跨页/页拖动定位用)
    {
        int r0=-1,r1=-1;
        for(int k=0;k<(int)s_ldKind.size()&&(r1<0);k++){
            if(s_ldKind[k]!=0)continue;
            if(r0<0){r0=k;continue;}
            r1=k;
        }
        s_panelDbg.rowTop0=(r0<0)?0.f:s_ldTop[r0];
        s_panelDbg.rowH=(r0<0)?0.f:s_ldBot[r0]-s_ldTop[r0];
        s_panelDbg.rowStep=(r1<0)?s_panelDbg.rowH:(s_ldTop[r1]-s_ldTop[r0]);
        s_panelDbg.disp=s_ldDisp;
        s_panelDbg.rowKind=s_ldKind; s_panelDbg.rowRef=s_ldRef;
        s_panelDbg.rowTop=s_ldTop;   s_panelDbg.rowBot=s_ldBot;
        s_panelDbg.rowBtn=statusBtnSize;   // 行内图标按钮尺寸(眼/锁/链接命中用)
    }
    ImGui::EndChild();   // (#15076-6) 图层列表滚动区结束(顶部按钮行固定不滚)

    // (#15094-4/#15099-3) 拖动 ghost: 被拖图层名/页名跟随指针(前景层, 不受列表裁切)
    if(s_lst.dragMode&&s_lst.dragFrom>=0&&s_lst.dragFrom<(int)ctx.layers.size()){
        Layer*gl=ctx.layers[s_lst.dragFrom].get();
        if(gl){
            ImDrawList*fd=ImGui::GetForegroundDrawList();
            const float gw=std::max(uiPx(120),ImGui::CalcTextSize(gl->name.c_str()).x+uiPx(20));
            const float gh=ImGui::GetFrameHeight()+uiPx(6);
            const ImVec2 gp={ImGui::GetIO().MousePos.x+uiPx(12),
                             ImGui::GetIO().MousePos.y-gh*0.5f};
            fd->AddRectFilled(gp,gp+ImVec2(gw,gh),IM_COL32(30,30,36,235),uiPx(4));
            fd->AddRect(gp,gp+ImVec2(gw,gh),kDropIndCol,uiPx(4),1.5f);
            fd->AddText({gp.x+uiPx(8),gp.y+(gh-ImGui::GetTextLineHeight())*0.5f},
                        mpTextHi(255),gl->name.c_str());
        }
    }
    // (#15099-3/#2974) 整组拖动 ghost(页/帧共用): 组名(P序号/帧序号)跟随指针
    if(s_lst.pgDrag&&s_lst.dragPg>=0){
        int ord=0;
        for(int k=0;k<(int)s_ldKind.size();k++){
            if(s_ldKind[k]!=1&&s_ldKind[k]!=2)continue;
            ord++;
            if(s_ldRef[k]==s_lst.dragPg)break;
        }
        char pbuf[32];
        if(ctx.animMode)snprintf(pbuf,sizeof pbuf,"%s%d",_("帧 "),ord>0?ord:(s_lst.dragPg+1));
        else snprintf(pbuf,sizeof pbuf,"%s P%d",_("页面"),ord>0?ord:(s_lst.dragPg+1));
        ImDrawList*fd=ImGui::GetForegroundDrawList();
        const float gw=std::max(uiPx(120),ImGui::CalcTextSize(pbuf).x+uiPx(20));
        const float gh=ImGui::GetFrameHeight()+uiPx(6);
        const ImVec2 gp={ImGui::GetIO().MousePos.x+uiPx(12),
                         ImGui::GetIO().MousePos.y-gh*0.5f};
        fd->AddRectFilled(gp,gp+ImVec2(gw,gh),IM_COL32(30,30,36,235),uiPx(4));
        fd->AddRect(gp,gp+ImVec2(gw,gh),kDropIndCol,uiPx(4),1.5f);
        fd->AddText({gp.x+uiPx(8),gp.y+(gh-ImGui::GetTextLineHeight())*0.5f},
                    mpTextHi(255),pbuf);
    }

    // (#15094-2) 底部高度调节条: 按住上下拖改变面板高度(记忆为用户高度)。
    // ImGui 原生四边 resize 的 hover 会被填满底边的列表 child 抢走
    // (ItemHoverable 要求 HoveredWindow==本窗口), 故显式给出手柄;
    // 顶边/标题栏边缘的原生 resize 仍然可用。
    // hit 区把窗口底部留白(WindowPadding.y)一并纳入 → 面板最下沿可直接抓起;
    // 列表 child 高度已减 gripH+ItemSpacing, 外层内容不溢出(配合 NoScrollbar)。
    {
        ImVec2 gp=ImGui::GetCursorScreenPos();
        float gw=ImGui::GetContentRegionAvail().x;
        const float gripHitH=gripH+ImGui::GetStyle().WindowPadding.y;
        ImGui::InvisibleButton("##layerResizeGrip",ImVec2(gw,gripHitH));
        bool gHov=ImGui::IsItemHovered(), gAct=ImGui::IsItemActive();
        bool gJust=ImGui::IsItemActivated();     // 起拖帧: 基准=当前高度(该帧MouseDelta是跳变, 不累加)
        if(gHov||gAct) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        if(gJust) s_panelUserH=ImGui::GetWindowSize().y;
        if(gAct&&!gJust){
            s_panelUserSized=true;
            s_panelUserH=std::clamp(s_panelUserH+ImGui::GetIO().MouseDelta.y,minH,maxH);
        }
        s_panelDbg.gripTop=gp.y;      // 自动化: 手柄 hit 区顶边/高度(据此定位拖拽坐标)
        s_panelDbg.gripHitH=gripHitH;
        ImDrawList*rdl=ImGui::GetWindowDrawList();
        const float cy=gp.y+gripH*0.5f, half=std::min(gw*0.3f,uiPx(34));
        ImU32 rcol=gAct?kDropIndCol:(gHov?eIcHi(220):eIc(130));
        for(int r=-1;r<=1;r++)
            rdl->AddLine({gp.x+gw*0.5f-half,cy+r*uiPx(3)},{gp.x+gw*0.5f+half,cy+r*uiPx(3)},rcol,uiPx(1.6f));
        if(gHov)uiTip("%s",_("拖动改变高度"));
    }

    // ── 图层右键菜单 (需求#2734-7) ──
    // 窗口级OpenPopup(与BeginPopup同ID作用域), 在列表child外执行
    if(openLayerCtxMenu) ImGui::OpenPopup("##layerCtxMenu");
    if(ImGui::BeginPopup("##layerCtxMenu")){
        int mi=s_ctxMenuLayerIdx;
        if(mi>=0&&mi<(int)ctx.layers.size()){
            Layer*ml=ctx.layers[mi].get();
            bool upOk=layerMoveOK(ctx,mi,mi+1);   // (#2755/#13498) 与顶部上移/下移按钮同一判定
            bool dnOk=layerMoveOK(ctx,mi,mi-1);
            // (#15080-2) 页面结构工程: 整页组块移动(边界判定由movePage+toast);
            // 普通工程: 单层移动(原判定)
            const int mp=ml?((ml->page>=0?ml->page:ctx.pdfEditPage)):-1;
            const bool pageStruct=ctx.hasPageStructure()&&mp>=0;
            ImGui::BeginDisabled(editorReadOnlyActive());   // (#3038) 只读模式: 图层菜单修改项禁用
            if(ImGui::MenuItem(_("上移"),nullptr,false,pageStruct||upOk)){
                if(pageStruct){ if(!ctx.movePage(mp,true))g_viewer.showToast(_("页面已在最上层")); }
                else ctx.moveLayer(mi,mi+1,ImGui::GetIO().KeyCtrl);
                pushHistorySnapshot();
            }
            if(ImGui::MenuItem(_("下移"),nullptr,false,pageStruct||dnOk)){
                if(pageStruct){ if(!ctx.movePage(mp,false))g_viewer.showToast(_("页面已在最下层")); }
                else ctx.moveLayer(mi,mi-1,ImGui::GetIO().KeyCtrl);
                pushHistorySnapshot();
            }
            ImGui::Separator();
            // 新建蒙版(#2777): 在右键图层上方新建全透明蒙版图层, 命名"蒙版<id>"禁止同名
            if(ImGui::MenuItem(_("新建蒙版"))){
                Layer* nl=ctx.addLayerAt(mi+1,ctx.uniqueLayerName(_("蒙版")));
                if(nl){
                    nl->isMaskLayer=true;   // (#2750-1) 纯标记化蒙版层
                    nl->isTextMask=false;
                    nl->maskTexDirty=false; // 蒙版层不使用eraseMask纹理
                }
                pushHistorySnapshot();
            }
            if(ImGui::MenuItem(_("新建图层"))){
                // (#2755/#13499) 自动命名"图层<id>", 禁止同名
                ctx.addLayerAt(mi+1,ctx.uniqueLayerName(_("图层")));pushHistorySnapshot();
            }
            if(ImGui::MenuItem(_("复制图层"))){
                editorFlushPendingStrokeReadbacks(); // 复制用CPU像素, 在飞笔迹先落地
                if(duplicateSelectedLayers(ctx)) pushHistorySnapshot();
            }
            // (#2791/#13681) 图层改名: 行内输入框改名, 重名自动追加数字后缀(严格禁重名)
            if(ImGui::MenuItem(_("图层改名"))){
                editorBeginLayerRename(mi);
            }
            ImGui::Separator();
            // (#2755/#13496) 合并图层: 同类合并所有选中的图层(与顶部按钮同一入口)
            if(ImGui::MenuItem(_("合并图层"))){ mergeSelectedLayersUI(ctx); }
            ImGui::Separator();
            // (#2757/#13502,#13505) 隐藏其他: 未选中图层全部隐藏(选中层可见性保持不变)
            // (#13505) 全部可见: 所有图层设为可见; 两者状态已一致时置灰, 不静默无反应
            if(ImGui::MenuItem(_("隐藏其他"),nullptr,false,hideOthersAvailable(ctx))){
                editorHideOtherLayers();
            }
            if(ImGui::MenuItem(_("全部可见"),nullptr,false,showAllAvailable(ctx))){
                editorShowAllLayers();
            }
            // ── 像素图层专属: 转换为蒙版 (需求#2734-8) ──
            // (#2750-1) 纯标记化: 蒙版层=完整RGBA像素图层+isMaskLayer标记,
            // 像素原样保留(强度=alpha), 双向转换无损; 不再提取eraseMask
            if(!ml->isMaskLayer&&!ml->isCurveLayer&&ImGui::MenuItem(_("转换为蒙版"))){
                ml->isMaskLayer=true;
                ml->isTextMask=false;
                ml->maskTexDirty=false;             // 蒙版层不使用eraseMask纹理
                ml->markDirtyRect(0,0,ml->w-1,ml->h-1);   // texDirty→pixels上传texHandle
                ml->name=ctx.uniqueLayerName(_("蒙版"));   // (#2755/#13499) 改名"蒙版<id>"禁止同名
                ctx.markDirty();
                pushHistorySnapshot();
            }
            // ── 蒙版图层专属: 转换为图片 (需求#2750-2) ──
            // 去除蒙版标记变回像素图层; 被调色(maskLinks)关联时拒绝转换
            if(ml->isMaskLayer&&!ml->isCurveLayer&&ImGui::MenuItem(_("转换为图片"))){
                const Layer* linker=nullptr;
                for(auto&l2:ctx.layers){
                    if(!l2||l2.get()==ml||l2->adjust.isDefault()||!l2->adjust.hasLinks())continue;
                    for(uint32_t hid:l2->adjust.maskLinks){
                        if(hid==ml->histId){linker=l2.get();break;}
                    }
                    if(linker)break;
                }
                if(linker){
                    char tmsg[256];
                    snprintf(tmsg,sizeof tmsg,_("已关联图层%s，无法转换"),
                             linker->name.c_str());
                    // (#2893) 图层名动态 → 稳定身份键
                    g_viewer.showToast(tmsg, g_config.toastDuration,
                                       kToastColDefault, "已关联图层，无法转换");
                }else{
                    ml->isMaskLayer=false;
                    ml->markDirtyRect(0,0,ml->w-1,ml->h-1);
                    ml->name=ctx.uniqueLayerName(_("图层"));  // (#2755/#13499) 改名"图层<id>"禁止同名
                    ctx.markDirty();
                    pushHistorySnapshot();
                }
            }
            ImGui::EndDisabled();   // (#3038) 只读门控(图层菜单)
        }
        ImGui::EndPopup();
    }
    ImGui::End();
}

// ============================================================================
// 系统剪贴板互通 (跨fcc进程复制/粘贴) — 统一走 clipboard_util
// 图像: PNG+CF_DIBV5+CF_DIB 三格式写 / PNG→DIBV5→DIB 读(透明通道无损);
// 新鲜度: 序列号跟踪, 其他进程/应用复制(系统剪贴板更新)后粘贴最新数据
// ============================================================================
// 系统剪贴板图像较本进程上次写入新 → 导入s_clip(画布偏移取FCC meta);
// 返回true=已导入(调用方粘贴最新数据)
static bool importSystemImageIntoClip(){
    if(!cliputil::changedSinceOurWrite())return false;
    if(!cliputil::hasImage())return false;
    std::vector<uint8_t> rgba;int w=0,h=0,ox=0,oy=0;
    if(!cliputil::readImage(rgba,w,h,&ox,&oy)||w<=0||h<=0)return false;
    s_clip.pixels=std::move(rgba);s_clip.w=w;s_clip.h=h;
    s_clip.offsetX=ox;s_clip.offsetY=oy;
    return true;
}

// ============================================================================
// 选区像素操作包装函数 (供右键菜单调用)
// ============================================================================
bool editorCopySelection(){
    auto&ctx=editorCtx();
    if(!copySelection(ctx,s_clip))return false;
    // 同步写系统剪贴板(PNG+DIB三格式+画布偏移meta, 跨fcc进程透明无损)
    if(s_clip.w>0&&s_clip.h>0&&!s_clip.pixels.empty())
        cliputil::writeImage(s_clip.pixels.data(),s_clip.w,s_clip.h,
                             s_clip.offsetX,s_clip.offsetY);
    return true;
}
bool editorCutSelection(){
    auto&ctx=editorCtx();
    if(!cutSelection(ctx,s_clip))return false;
    if(s_clip.w>0&&s_clip.h>0&&!s_clip.pixels.empty())
        cliputil::writeImage(s_clip.pixels.data(),s_clip.w,s_clip.h,
                             s_clip.offsetX,s_clip.offsetY);
    return true;
}
bool editorPasteSelection(){
    auto&ctx=editorCtx();
    // 跨进程: 系统剪贴板有更新的图像 → 先导入s_clip(粘贴最新数据)
    importSystemImageIntoClip();
    if(s_clip.w<=0)return false;
    pasteSelection(ctx,s_clip);
    return true;
}
// 删除: 直接清除选中且未锁定像素图层在作用范围内的像素 (需求#2734-10)
// 不再创建"删除mask"图层; 作用范围=选区∩范围蒙版, 无选区且无范围时清空整层
// (#2740) GPU clipRT(R8, 选区∩范围蒙版并集GPU化)+computeMaskBBox回读undo增量
void editorDeleteSelection(){
    auto&ctx=editorCtx();
    auto targets=ctx.collectPaintTargets();
    if(targets.empty())return;
    editorFlushPendingStrokeReadbacks();
    for(Layer*tl:targets)bakeAdjustForEdit(tl);   // 调色层先烘焙 (需求#2734-6)
    render::TexHandle clipRT=buildCanvasClipRT(ctx);
    int cbbox[4];
    if(clipRT!=render::INVALID_TEX)
        computeMaskBBox(clipRT,ctx.canvasW,ctx.canvasH,cbbox);
    const int* clipBB=(clipRT!=render::INVALID_TEX)?cbbox:nullptr;
    for(Layer*l:targets)
        clearLayerPixelsInCanvasClip(l,clipRT,ctx.canvasW,ctx.canvasH,clipBB);
    if(clipRT!=render::INVALID_TEX&&render::g_backend)
        render::g_backend->destroyTexture(clipRT);
    ctx.markDirty();
    pushHistorySnapshot();
}
bool editorHasClipboardData(){
    // 内部剪贴板 或 系统剪贴板图像(跨进程/其他应用复制)
    return s_clip.w>0||cliputil::hasImage();
}

// ============================================================================
// 辅助: 检测是否为编辑工具(会修改像素)
// ============================================================================
static bool isEditTool(Tool t){
    return t==Tool::Brush||t==Tool::Eraser||t==Tool::Fill||t==Tool::Gradient||t==Tool::Text;
}

// 右键拖动选区状态
static bool s_rmbDrag=false; static float s_rmbSx=0,s_rmbSy=0;
static bool s_rmbMoved=false;

// 左键拖动持续追踪: 一旦鼠标按下在图片上开始拖动, 即使鼠标移出图片区域也继续追踪
// 移到文件作用域, 以便在inPanel检查前也能重置释放状态
static bool s_dragActive=false;
static Tool s_dragTool=Tool::None;

// (#14072-2) LMB命中锚点按住的锁存(编辑工具不起笔迹/不显环)。提到文件作用域:
// 面板内/窗口拖动期的释放也要解锁 — 锁存残留会长期抑制画笔反色光标(#2972)。
static bool s_lmbAnchorPress=false;

// (#2963) 单像素合成采样: 从各可见图层直接计算单像素合成颜色(避免全量
// compositeLayers), 矢量层走GPU异步采样(vecPickSample, 未就绪跳过该层)。
// 取色器取色与像素放大镜共用(原Eyedropper case内lambda提取全局化)。
static void editorSamplePixelComposite(EditorContext& ctx, int px, int py,
                                       uint8_t out[4]){
    out[0]=out[1]=out[2]=out[3]=0;
    for(auto&lyr:ctx.layers){
        if(!lyr||!lyr->visible||lyr->opacity<=0.f)continue;
        // 蒙版图层: 只限编辑范围, 不参与合成(#2734语义纠正: 不擦除下方)
        if(lyr->isMaskLayer)continue;
        // (#2820/#13999) 普通线框层不参与取色; 矢量图线框层=单像素回读GPU矢量内容
        if(lyr->isCurveLayer&&!lyr->isVectorLayer)continue;
        int ox=(int)lyr->effOffX(),oy=(int)lyr->effOffY();   // (#3046) 取色命中=有效偏移位置
        int lx=px-ox,ly=py-oy;
        if(lx<0||lx>=lyr->w||ly<0||ly>=lyr->h)continue;
        uint8_t vecPx[4]={0,0,0,0};
        bool vecSrc=false;
        const uint8_t*src=lyr->rowPtr(ly)+lx*4;
        if(lyr->isCurveLayer){
            if(!vecPickSample(*lyr,px,py,vecPx))continue;  // 异步采样未就绪跳过(下帧起生效)
            src=vecPx; vecSrc=true;                        // 矢量内容已是最终像素
        }
        float sa=(src[3]/255.f)*lyr->opacity;
        if(!vecSrc&&lyr->hasEraseMask()){
            uint8_t em=lyr->eraseMask[(size_t)ly*lyr->w+lx];
            if(em>0)sa*=(1.f-em/255.f);
        }
        if(sa<=0.f)continue;
        float da=out[3]/255.f;
        float outA=sa+da*(1.f-sa);
        if(outA<1e-6f)continue;
        float invOutA=1.f/outA;
        for(int c=0;c<3;c++){
            float s=src[c]/255.f,d=out[c]/255.f;
            out[c]=(uint8_t)std::clamp((s*sa+d*da*(1.f-sa))*invOutA*255.f,0.f,255.f);
        }
        out[3]=(uint8_t)std::clamp(outA*255.f,0.f,255.f);
    }
}

// (#2963) 像素放大镜光标: 取色器同款鼠标右下5x5像素放大窗口(越屏翻到
// 左/上), 中心像素反色边框(1px)。原Eyedropper工具专属, 像素放大勾选/
// 取色模式全局显示。
static void drawPixelZoomCursor(EditorContext& ctx, ImDrawList* dl,
                                float mx, float my, int ix, int iy){
    auto&v=g_viewer;
    float zoomBoxSize=60.f;               // 放大窗口屏幕尺寸
    float zoom=zoomBoxSize/5.f;           // 5x5像素放大到60px
    ImVec2 boxTL={mx+16,my+16};           // 放大窗口在鼠标右下方
    if(boxTL.x+zoomBoxSize>v.screenW)boxTL.x=mx-zoomBoxSize-16;
    if(boxTL.y+zoomBoxSize>v.screenH)boxTL.y=my-zoomBoxSize-16;
    dl->AddRectFilled(boxTL,{boxTL.x+zoomBoxSize,boxTL.y+zoomBoxSize},IM_COL32(20,20,30,230));
    dl->AddRect(boxTL,{boxTL.x+zoomBoxSize,boxTL.y+zoomBoxSize},IM_COL32(200,200,210,255),0,2.f,0);
    // 画5x5像素, 每格放大zoom倍(局部采样, 无需全量合成)
    for(int dy=-2;dy<=2;dy++){
        for(int dx=-2;dx<=2;dx++){
            int px=ix+dx,py=iy+dy;
            uint8_t rgba[4]={0,0,0,255};
            if(px>=0&&px<ctx.canvasW&&py>=0&&py<ctx.canvasH)
                editorSamplePixelComposite(ctx,px,py,rgba);
            ImU32 pc=IM_COL32(rgba[0],rgba[1],rgba[2],255);
            float cellX=boxTL.x+(dx+2)*zoom,cellY=boxTL.y+(dy+2)*zoom;
            dl->AddRectFilled({cellX,cellY},{cellX+zoom,cellY+zoom},pc);
        }
    }
    // 中心像素反色边框(1像素宽)
    uint8_t cp[4]={0,0,0,255};
    editorSamplePixelComposite(ctx,ix,iy,cp);
    ImU32 invCol=IM_COL32(255-cp[0],255-cp[1],255-cp[2],255);
    float cX=boxTL.x+2*zoom,cY=boxTL.y+2*zoom;
    dl->AddRect({cX,cY},{cX+zoom,cY+zoom},invCol,0,1.f,0);
}

// 画布交互: 在图片显示区域处理鼠标
// ============================================================================
static void handleCanvasInteraction(){
    // 每帧默认隐藏光标, 仅在鼠标位于图片区域内且工具为画笔/橡皮时才激活
    // 放在最前面确保所有提前return路径都隐藏光标
    g_cursorState.active=false;
    g_cursorState.arrowWanted=false;   // (#14072-5) 同理: 提前return路径不强制箭头
    g_cursorState.canvasHover=false;   // (#2972) 画布悬停标记: 环未上屏处必须有系统箭头
    auto&ctx=editorCtx();auto&v=g_viewer;
    s_txToolAfterFrame=-1;   // (#2952 R7) 帧初清除覆盖请求(tick 在本帧内登记)
    if(!v.dimsLoaded||ctx.canvasW<=0)return;

    // ── 预览模式: 看图模式语义, 禁用一切画布编辑交互 ──
    // 点击图片区域(v键等效)退出预览
    if(ctx.previewMode){
        float mx0=ImGui::GetIO().MousePos.x,my0=ImGui::GetIO().MousePos.y;
        bool onImg0=isMouseOnImage(mx0,my0);
        g_cursorState.canvasHover=onImg0;   // (#2972) 预览模式无环 → 画布区须有系统箭头
        if(onImg0&&ImGui::IsMouseClicked(ImGuiMouseButton_Left)){
            editorPreviewHandleClick();
            return;
        }
        // 滚轮仍允许缩放(看图模式体验), 平移交给看图模式行为: 此处直接返回跳过编辑工具
        return;
    }

    float mx=ImGui::GetIO().MousePos.x,my=ImGui::GetIO().MousePos.y;
    bool onImage=isMouseOnImage(mx,my);
    g_cursorState.canvasHover=onImage;   // (#2972) 环未真正上屏的帧(提前return/门控/族缺席)据此强制箭头
    // (#3038) 只读模式(#15380): 画布修改性输入(笔迹/橡皮/填充/渐变/选区/线框/图层
    // 移动与缩放)全部拦截并提示; 平移(Hand)、取色(Eyedropper)、滚轮看图缩放不受限。
    const bool roEdit = ctx.readOnlyMode && ctx.currentTool != Tool::Hand &&
                        ctx.currentTool != Tool::Eyedropper;
    // (#2678风主令·进入即时) 底图全量补齐完成前，需要底图CPU像素的工具(填充/魔术棒/
    // 取色/渐变/选区/线框)先等待补齐；画笔/橡皮/图层移动/平移走GPU编辑图层，
    // 进入即时即可画（不受后台补齐影响）。
    if (ctx.baseFullPending && onImage && ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
        ctx.currentTool != Tool::Brush && ctx.currentTool != Tool::Eraser &&
        ctx.currentTool != Tool::Move && ctx.currentTool != Tool::Hand) {
        waitForEditorFullBase();
    }
    // (#2678) CPU像素类工具(填充/魔术棒/取色/渐变/选区/线框)读l->pixels —
    // 在飞笔画异步回读先落地(通常已完成零等待; 画笔/橡皮GPU路径不冲刷保持零阻塞)
    if (!s_pendingStrokes.empty() && ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
        ctx.currentTool != Tool::Brush && ctx.currentTool != Tool::Eraser &&
        ctx.currentTool != Tool::Move && ctx.currentTool != Tool::Hand) {
        editorFlushPendingStrokeReadbacks();
    }
    auto inPanel=[&](PanelSnapState&s)->bool{return s.valid&&mx>=s.pos_x&&mx<=s.pos_x+s.w&&my>=s.pos_y&&my<=s.pos_y+s.h;};

    // 鼠标释放: 无论在面板内还是画布上释放, 都必须清除拖拽追踪状态
    bool mouseLRel0=ImGui::IsMouseReleased(ImGuiMouseButton_Left);

    // ★ 关键修复: 当ImGui正在拖动窗口(面板)时, 完全跳过画布交互
    // 防止面板拖动(MouseDelta改offset)和Hand拖动(绝对delta改offset)同时执行导致位置混乱
    // 注意: MovingWindow检测比inBlockedPanel更可靠, 因为面板位置是上一帧的, 
    // 而MovingWindow反映当前帧的真实拖动状态
    if(GImGui->MovingWindow!=nullptr){
        if(mouseLRel0){
            s_dragActive=false;
            s_paint.painting=false; s_paint.gpuActive=false; s_paint.gpuLayer=nullptr;
            s_sel.sel=false;
            s_grad.drag=false;
            s_lmbAnchorPress=false;   // (#2972) 锁存须随释放解除: 否则环被长期抑制(光标不显示)
            editorVectorGradientCancel();   // (#2820/#14009-3) 面板拖动中断渐变填充
        }
        if(ImGui::IsMouseReleased(ImGuiMouseButton_Right)){ s_rmbDrag=false; s_rmbMoved=false; }
        return;
    }

    // 检测鼠标是否在任何有焦点的ImGui窗口内(编辑器面板/选择器/对话框等)
    // 非画布交互窗口都应阻止鼠标消息透传给画布
    bool inBlockedPanel = inPanel(s_leftPanel)||inPanel(s_rightPanel);
    // 遍历所有活跃的ImGui窗口, 检测鼠标是否在其中
    {
        ImGuiContext*g=ImGui::GetCurrentContext();
        for(ImGuiWindow*win:g->Windows){
            if(!win->WasActive)continue;
            // 跳过无尺寸的宿主窗口(如保存对话框的宿主)
            if(win->Size.x<2||win->Size.y<2)continue;
            // 跳过隐藏窗口
            if(win->Hidden)continue;
            // 跳过全屏宿主窗口(##fcc覆盖整个屏幕, 不应阻挡画布交互)
            if(win->Flags & ImGuiWindowFlags_NoBackground)continue;
            if(strcmp(win->Name,"##fcc")==0)continue;
            if(strcmp(win->Name,"##EdSaveDlgHost")==0)continue;
            ImVec2 wMin=win->Pos, wMax={win->Pos.x+win->Size.x,win->Pos.y+win->Size.y};
            if(mx>=wMin.x&&mx<=wMax.x&&my>=wMin.y&&my<=wMax.y){inBlockedPanel=true;break;}
        }
    }
    // 面板内释放: 清除所有拖拽状态, 不提交历史快照
    if(mouseLRel0&&inBlockedPanel){
        s_dragActive=false;
        s_paint.painting=false; s_paint.gpuActive=false; s_paint.gpuLayer=nullptr;
        s_sel.sel=false;
        s_grad.drag=false;
        s_lmbAnchorPress=false;   // (#2972) 面板内释放同样解锁存: 残留会长期抑制画笔环
        editorVectorGradientCancel();   // (#2820/#14009-3) 面板内释放取消渐变填充
    }
    if(ImGui::IsMouseReleased(ImGuiMouseButton_Right)&&inBlockedPanel){ s_rmbDrag=false; s_rmbMoved=false; }

    if(inBlockedPanel)return;

    // 画布上释放: 清除拖拽追踪 (后续的tool释放逻辑会处理状态/历史)
    if(mouseLRel0) s_dragActive=false;

    // 滚轮缩放: 编辑器激活时 (拖拽曲线时滚轮用于缩放曲线, 不缩放画布/图层)
    // (#2620) 悬停控制点时滚轮缩放线框(input_handler统一处理), 画布/图层不缩放
    float wheel=ImGui::GetIO().MouseWheel;
    bool hoverAnchorZoom = g_overlay.visible && g_overlay.hoverCurveIdx >= 0 &&
                           g_overlay.hoverAnchorIdx >= 0;
    if(onImage&&std::abs(wheel)>0.01f&&!g_overlay.isDraggingCurve&&!hoverAnchorZoom){
        if(ctx.currentTool==Tool::Move&&!roEdit){   // (#3038) 只读模式: 图层缩放禁用
            // Move工具: 滚轮缩放所有选中图层, 以鼠标位置为缩放中心
            // 步进单位=屏幕显示像素(Shift按下=1像素), 参考边=图层当前显示长边
            int stepPx=ImGui::GetIO().KeyShift?1:(int)s_layerScaleSpeed;
            const int dir=wheel>0?1:-1;
            auto selIndices=ctx.getSelectedIndices();
            bool allOk=!selIndices.empty();
            for(int idx:selIndices){
                if(idx<0||idx>=(int)ctx.layers.size()||ctx.layers[idx]->locked){allOk=false;break;}
            }
            if(allOk){
                float mouseCXL, mouseCYL;
                screenToCanvas(mx, my, mouseCXL, mouseCYL);
                float ccx=ctx.canvasW*0.5f, ccy=ctx.canvasH*0.5f;
                // 画布像素→屏幕显示像素比例(显示区屏幕尺寸=baseW/baseH*scale)
                float pxX=(ctx.canvasW>0)?(v.baseW*v.scale)/ctx.canvasW:1.f;
                float pxY=(ctx.canvasH>0)?(v.baseH*v.scale)/ctx.canvasH:1.f;
                bool anyCurve=false;
                for(int idx:selIndices){
                    Layer* sl=ctx.layers[idx].get();
                    if(sl->isCurveLayer){
                        if(sl->isVectorLayer){
                            // (#3318) 矢量图层: 滚轮=摆放缩放(朝鼠标, 与普通层同公式
                            // →显示行为一致) — 变换保留在层摆放(数据不动, 动画渲染
                            // 表现); 继承链下游/动画帧经摆放对账同帧跟随
                            float refDispPx=std::max(sl->w*sl->scaleX*pxX, sl->h*sl->scaleY*pxY);
                            float refCanvasPx=std::max(sl->w*sl->scaleX, sl->h*sl->scaleY);
                            float fb=(refCanvasPx>2.f)?(refCanvasPx+stepPx)/refCanvasPx:1.f;
                            float factor=wheelPixelStepFactor(refDispPx,dir,(float)stepPx,fb);
                            float exN=(mouseCXL-ccx)*(1.f-factor) + sl->effOffX()*factor;
                            float eyN=(mouseCYL-ccy)*(1.f-factor) + sl->effOffY()*factor;
                            sl->offsetX = exN - sl->fccOffX;
                            sl->offsetY = eyN - sl->fccOffY;
                            sl->scaleX *= factor;
                            sl->scaleY *= factor;
                            sl->scaleX = std::max(sl->scaleX, 0.01f);
                            sl->scaleY = std::max(sl->scaleY, 0.01f);
                        } else {
                            anyCurve=true;
                            float bMinX=1e30f,bMinY=1e30f,bMaxX=-1e30f,bMaxY=-1e30f;
                            for(auto&curvePts:sl->curveAnchors){
                                for(auto&pt:curvePts){
                                    bMinX=std::min(bMinX,pt.x); bMinY=std::min(bMinY,pt.y);
                                    bMaxX=std::max(bMaxX,pt.x); bMaxY=std::max(bMaxY,pt.y);
                                }
                            }
                            float refDispPx=normalizedBboxSpanPx(bMinX,bMaxX,bMinY,bMaxY,
                                 v.baseW*v.scale,v.baseH*v.scale);
                            float refCanvasPx=(float)std::max(ctx.canvasW,ctx.canvasH);
                            float fb=(refCanvasPx>2.f)?(refCanvasPx+stepPx)/refCanvasPx:1.f;
                            float factor=wheelPixelStepFactor(refDispPx,dir,(float)stepPx,fb);
                            float mxN=mouseCXL/ctx.canvasW, myN=mouseCYL/ctx.canvasH;
                            for(auto&curvePts:sl->curveAnchors){
                                for(auto&pt:curvePts){
                                    pt.x = mxN + (pt.x - mxN) * factor;
                                    pt.y = myN + (pt.y - myN) * factor;
                                }
                            }
                        }
                    } else {
                        float refDispPx=std::max(sl->w*sl->scaleX*pxX, sl->h*sl->scaleY*pxY);
                        float refCanvasPx=std::max(sl->w*sl->scaleX, sl->h*sl->scaleY);
                        float fb=(refCanvasPx>2.f)?(refCanvasPx+stepPx)/refCanvasPx:1.f;
                        float factor=wheelPixelStepFactor(refDispPx,dir,(float)stepPx,fb);
                        // (#3046) 缩放朝鼠标作用在有效偏移(视觉位置), 摆放吸收变换(offset不变)
                        float exN=(mouseCXL-ccx)*(1.f-factor) + sl->effOffX()*factor;
                        float eyN=(mouseCYL-ccy)*(1.f-factor) + sl->effOffY()*factor;
                        sl->offsetX = exN - sl->fccOffX;
                        sl->offsetY = eyN - sl->fccOffY;
                        sl->scaleX *= factor;
                        sl->scaleY *= factor;
                        sl->scaleX = std::max(sl->scaleX, 0.01f);
                        sl->scaleY = std::max(sl->scaleY, 0.01f);
                    }
                }
                if(anyCurve) syncOverlayFromCurveLayers();
                ctx.markDirty();
            }
        } else {
            // 非Move工具: 滚轮缩放整个画布视图, 以鼠标位置为中心 (即时, 不用动画)
            // Shift按下=1显示像素步进(参考边=画布显示长边=baseW/baseH*scale屏幕px)
            float oldScale=v.scale;
            const int dir=wheel>0?1:-1;
            const float baseFactor=wheel>0?1.1f:0.9f;
            float refDispPx=std::max(v.baseW*oldScale, v.baseH*oldScale);
            float factor=ImGui::GetIO().KeyShift ? wheelPixelZoomFactor(refDispPx,dir,baseFactor) : baseFactor;
            float newScale=std::clamp(oldScale*factor,0.05f,32.f);
            // 严禁跳过50%整数倍(actualZoom空间): 若目标跨过, 停在该值
            // actualZoom = baseW/naturalW * scale * 100
            // snap点(N*50%)对应的scale = N*0.5 * naturalW/baseW
            {
                float ratio = (v.currentNaturalW>0 && v.baseW>0) ?
                    (float)v.currentNaturalW / v.baseW : 1.0f;
                // 转到actualZoom空间找snap点
                float oldZoom = oldScale / ratio;
                float newZoom = newScale / ratio;
                float lo=std::min(oldZoom,newZoom), hi=std::max(oldZoom,newZoom);
                float snapZ=std::ceil(lo*2.f)*0.5f;
                if(snapZ>lo+0.001f && snapZ<=hi) {
                    if((newZoom<oldZoom && snapZ<oldZoom) || (newZoom>oldZoom && snapZ>oldZoom)) {
                        newScale = snapZ * ratio;
                    }
                }
            }
            // 以鼠标位置为缩放中心: 鼠标对应的画布坐标在缩放前后不变
            // cx0 = screenW*0.5 + offsetX (画布中心在屏幕上的x)
            // 鼠标到画布中心的屏幕距离 = mx - cx0
            // 缩放后该距离变为 (mx-cx0)*newScale/oldScale
            // newCenter = mx - (mx-cx0)*newScale/oldScale
            // newOffsetX = newCenter - screenW*0.5
            float cx0=v.screenW*0.5f+v.offsetX;
            float cy0=v.screenH*0.5f+v.offsetY;
            float newCenterX=(float)mx-((float)mx-cx0)*(newScale/oldScale);
            float newCenterY=(float)my-((float)my-cy0)*(newScale/oldScale);
            v.offsetX=newCenterX-v.screenW*0.5f;
            v.offsetY=newCenterY-v.screenH*0.5f;
            v.targetOffsetX=v.offsetX;
            v.targetOffsetY=v.offsetY;
            v.scale=newScale;
            v.targetScale=newScale;
            v.needsUpdate=true;
        }
    }

    float cx,cy;screenToCanvas(mx,my,cx,cy);
    bool inCanvas=(cx>=0&&cx<ctx.canvasW&&cy>=0&&cy<ctx.canvasH);
    Layer*l=ctx.activeLayer();

    bool lDown,lClick,lRel;
    {
        // s_dragActive/s_dragTool 已移到文件作用域, 在inPanel检查前也能重置
        bool mouseLDown=ImGui::IsMouseDown(ImGuiMouseButton_Left);
        bool mouseLClick=ImGui::IsMouseClicked(ImGuiMouseButton_Left);
        if(mouseLClick&&onImage&&!s_dragActive&&!inBlockedPanel&&!roEdit){s_dragActive=true;s_dragTool=ctx.currentTool;}
        // mouseLRel0已在函数开头处理过s_dragActive=false
        bool dragTrack=s_dragActive&&!inBlockedPanel;
        // (#2952 D5diag) imgio鼠标消费观测(--debug): 按住态翻转/点击/释放沿
        // 必打, 静止期0.15s节流 — 定位注入拖动链断点(消息入队vs NewFrame消费)
        {
            static double s_d5ioT=-1.0; static bool s_d5ioDn=false;
            const bool ioRel=ImGui::IsMouseReleased(ImGuiMouseButton_Left);
            if(mouseLDown!=s_d5ioDn||mouseLClick||ioRel||ImGui::GetTime()-s_d5ioT>0.15){
                s_d5ioT=ImGui::GetTime(); s_d5ioDn=mouseLDown;
                const ImGuiIO& io_=ImGui::GetIO();
                dbgPrint("[D5diag] io(%.1f,%.1f) d=%d c=%d r=%d onImg=%d dragT=%d\n",
                         io_.MousePos.x,io_.MousePos.y,(int)mouseLDown,(int)mouseLClick,
                         (int)ioRel,(int)onImage,(int)(onImage||dragTrack));
            }
        }
        lDown=mouseLDown&&(onImage||dragTrack);
        lClick=mouseLClick&&onImage;
        lRel=mouseLRel0;
    }
    bool rDown=ImGui::IsMouseDown(ImGuiMouseButton_Right)&&onImage;
    bool rClick=ImGui::IsMouseClicked(ImGuiMouseButton_Right)&&onImage;
    bool rRel=ImGui::IsMouseReleased(ImGuiMouseButton_Right);
    // (#3038) 只读模式: 编辑类按下/点击一律作废(释放沿保留以清残留拖拽态), 点击给提示
    if (roEdit && (lClick || rClick)) editorReadOnlyBlocked();
    if (roEdit) { lDown=false; lClick=false; rDown=false; rClick=false; }
    bool ctrl=ImGui::GetIO().KeyCtrl;

    // 右键功能: 当右键在图片上按下且s_rightClickTool!=Curve时,
    // 将右键映射为左键操作, 使工具(画笔/橡皮/填充等)通过右键执行编辑功能
    // 不改变ctx.currentTool(面板始终显示当前工具属性), 工具操作用s_rmbActiveTool决定
    static Tool s_rmbActiveTool=Tool::None; // 右键激活的工具(Tool::None=未激活)
    static bool s_rmbPendingRestore=false;
    // (#14072-9) 右键画笔=背景色笔迹(含alpha通道: 右键笔迹透明度=背景色alpha)
    static bool s_rmbPaint=false;
    // 上一帧的延迟恢复
    if(s_rmbPendingRestore){
        s_rmbPendingRestore=false;
        s_rmbActiveTool=Tool::None;
        s_rmbPaint=false;
    }
    // 右键按下: 记录要执行的工具, 映射为左键按下/点击
    // (#2878统一链) 矢量图模式+画笔工具: 右键=背景色矢量笔画(与左键**同一
    // 条渲染链**, 仅色/透明度=背景色) — 旧径走input_handler overlay贝塞尔
    // 线框链(锚点拟合丢失喷枪停留浓度)=右键笔迹与左键完全不同根因(风主令
    // #14489清理); 像素/非画笔工具的Curve右键功能保持原overlay线框语义
    // (#2895/#14683风主令) Curve右键功能的矢量笔画收尾按线框口径终化=闭合
    // 线框(Alt起笔=非闭合曲线/Ctrl起笔=矩形#14685), 见s_vecStroke.closeMode
    // (#2895/#14684风主令) 右键按下命中线框控制点=input_handler旋转/控制点菜单
    // 接管(与上方左键onBezierAnchor同findNearestAnchor口径): latch到释放 —
    // 旋转时只旋转, 不再同时画出新线框
    static bool s_rmbAnchorPress=false;
    bool onAnchorRmb=false;
    if(g_overlay.visible&&(rDown||rClick)){
        float dispW2=v.baseW*v.scale,dispH2=v.baseH*v.scale;
        float ccx2=v.screenW*0.5f+v.offsetX,ccy2=v.screenH*0.5f+v.offsetY;
        int ci2,ai2;
        if(findNearestAnchor(mx,my,ccx2,ccy2,dispW2,dispH2,
                             editor::editorOverlayRotDeg(),
                             g_config.bezierHandleRadius,ci2,ai2,
                             editor::editorOverlayFlipH()))
            onAnchorRmb=true;
    }
    if(rClick) s_rmbAnchorPress=onAnchorRmb;
    if(rRel) s_rmbAnchorPress=false;
    bool vecRmb=(s_rightClickTool==Tool::Curve)&&ctx.brush.vectorMode&&
                (ctx.currentTool==Tool::Brush);
    if(rClick&&onImage&&!ImGui::GetIO().KeyShift&&!s_rmbAnchorPress&&
       (!ctrl||vecRmb)&&s_rmbActiveTool==Tool::None){
        if(s_rightClickTool!=Tool::Curve||vecRmb){
            s_rmbActiveTool=vecRmb?Tool::Brush:s_rightClickTool;
            s_rmbPaint=(s_rmbActiveTool==Tool::Brush);   // (#14072-9) 背景色笔迹
            // 右键按下映射为左键按下/点击
            lDown=true;
            lClick=true;
            s_dragActive=true;
            s_dragTool=s_rmbActiveTool;
        }
    }
    // 右键按住期间: 持续映射为左键按住
    if(s_rmbActiveTool!=Tool::None&&rDown){
        lDown=true;
    }
    // 右键释放: 映射为左键释放, 下一帧清除
    if(rRel&&s_rmbActiveTool!=Tool::None){
        lRel=true;
        s_dragActive=false;
        s_rmbPendingRestore=true;
    }

    // 当右键激活时, 临时覆盖currentTool用于switch分发 (不改变实际currentTool)
    Tool actualTool=ctx.currentTool;
    if(s_rmbActiveTool!=Tool::None){
        ctx.currentTool=s_rmbActiveTool;
    }

    ImDrawList*dl=ImGui::GetForegroundDrawList();
    int ix=(int)cx,iy=(int)cy;

    // 编辑器曲线关联: overlay曲线 ↔ curve图层
    // 一个curve图层可包含多条曲线(union), overlay曲线按参与层(visible||选中)的顺序展开(#2756)
    // curve图层拥有自己的锚点数据(curveAnchors: vector<vector<CurvePt>>), 从锚点生成mask(并集)
    // 性能优化: mask只在锚点变化时重新生成, 选区只在mask变化时重建
    {
        // s_lastTotalCurves 和 s_curveMaskDirty 已在文件作用域声明

        // 统计当前curve图层(持索引: 参与谓词需图层索引判定选中)
        std::vector<int> curveLayers;
        for(int li=0;li<(int)ctx.layers.size();li++)
            if(ctx.layers[li]&&ctx.layers[li]->isCurveLayer)curveLayers.push_back(li);

        // overlay显示 = 有任何参与(visible||选中)curve图层 (或无curve图层时允许新建) (#2756)
        bool anyVis=false;
        for(int li:curveLayers) if(curveLayerActive(ctx,li)){anyVis=true;break;}
        // 无curve图层时保持overlay可见, 允许右键绘制新曲线
        g_overlay.visible=anyVis||curveLayers.empty();

        // (#2759) 参与层结构(口径=curveParticipationInfo: visible||选中, 锚点>=3)
        CurvePartInfo part=curveParticipationInfo(ctx);

        // (#2756风主令#13500) 选中的线框层集合变化即重建蒙版/选区: 新选中的线框/蒙版层(含隐藏)
        // 立刻构成编辑范围, 取消选中的线框层不再构成范围; 纯像素图层选中变化不触发(像素选区保持)
        static uint64_t s_lastSelSig=0;
        uint64_t selSig=0;
        for(int li:curveLayers)
            if(ctx.isLayerSelected(li)) selSig=selSig*1000003ull+(uint64_t)(li+1);
        if(selSig!=s_lastSelSig){
            s_lastSelSig=selSig;
            s_curveMaskDirty=true;
        }

        int curCount=(int)g_overlay.currentCurves().size();
        auto&curves=g_overlay.currentCurves();

        // (#2759) undo/redo恢复标志一次性读取(原实现warp与对账两处各自调用
        // isHistoryJustRestored(), 标志读后即清 — 按住Ctrl时第一处消费掉,
        // 第二处误判为非恢复帧 → 恢复态误入增删分支=错乱根源之一)
        bool justRestored=isHistoryJustRestored();

        // (#2735 需求4) 像素变形会话终结: 松开Ctrl即结束(风主令: 无0.9s等待,
        // 松开=编辑结束立即合并+回读+历史) / undo恢复=丢弃不合并
        if(s_warp.active){
            if(!ctrl||justRestored)
                curveWarpSessionEnd(!justRestored);
        }

        // ── (#2759/#13506) overlay曲线 ↔ curve图层 结构对账 ──
        // 层=权威数据源, overlay=交互缓冲。合法变更: overlay尾部追加新曲线(绘制/
        // 粘贴/魔术棒/Ctrl+A)→逐条建层; overlay删除曲线(删曲线/剪切/Ctrl+D清除)
        // →按锚点内容精确匹配移除对应层内曲线。参与集被外部改变(面板选中/眼睛/
        // 图层增删重排/复制/导入)→强制重建overlay对齐。旧实现仅按总数比较: 面板
        // 改选中/可见性后overlay未重建, 总数与逐层映射双错位 → 错位回写锚点(莫名
        // 复制别的线框)+误建新层+误删顶部线框层。
        bool dragging=g_overlay.isDraggingPoint||g_overlay.isDraggingCurve;
        bool mapTrusted=true;   // overlay↔层映射可信(锚点回写安全)
        if(justRestored){
            // undo/redo已按同一快照恢复层+overlay(结构一致), 仅更新基线
            s_prevPartSig=part.sig;
            s_prevPartTotal=curCount;
            s_lastTotalCurves=curCount;
            s_curveMaskDirty=true;
        } else if(!g_overlay.isDrawing&&!dragging){
            if(part.sig!=s_prevPartSig){
                // 参与集外部变化且overlay未随之重建 → 层=权威, 强制重建对齐
                syncOverlayFromCurveLayers();
                part=curveParticipationInfo(ctx);
                curCount=(int)curves.size();
                s_prevPartSig=part.sig;
                s_prevPartTotal=part.totalCurves;
                s_lastTotalCurves=part.totalCurves;
            } else if(curCount>part.totalCurves){
            // (#2759) 尾部无效曲线(<3锚点无法构成mask): 直接从overlay移除,
            // 否则计数永差 → 每帧重复进入本分支(历史快照刷屏)
            for(int ci=(int)curves.size()-1;ci>=part.totalCurves;ci--){
                if(!overlayCurveValid(curves[ci]))curves.erase(curves.begin()+ci);
            }
            curCount=(int)curves.size();
            // (#2735) 新建线框图层=增选: 保留既有选中(索引随插入平移), 追加新图层
            std::vector<int> prevSel=ctx.getSelectedIndices();
            int prevActive=ctx.activeLayerIdx;
            // (#2820/#14015-2) 选中图层中有矢量图线框图层 → 新画的线框默认矢量图模式
            // (建层循环前一次性快照判定: 插入会平移索引, 循环内逐条读取会错位)
            bool inheritVector=false;
            for(int idx:prevSel){
                if(idx<0||idx>=(int)ctx.layers.size())continue;
                Layer*pl=ctx.layers[idx].get();
                if(pl&&pl->isCurveLayer&&pl->isVectorLayer){inheritVector=true;break;}
            }
            // (#14072-2/#14072-3) 画笔勾选矢量图: 新画线框(右键功能=线框画的
            // 线框/Curve工具)自动成为矢量图线框 — 边线用当前画笔参数,
            // 命名"矢量图<id>"; 右键画的用背景色(左键=前景色), 均不自动绑定
            bool asVector=ctx.brush.vectorMode;
            // (#2920) 矢量层判定统一口径: 勾选矢量图或选中集含矢量线框层(继承
            // #14015-2) → 命名"矢量图<id>"/最上层插入/isVectorLayer/边线样式
            // 四处同源(旧实现命名按asVector、标志按asVector||inheritVector
            // → 继承层叫"线框01"却是矢量层, 面板名实不符)
            bool vecLayer=asVector||inheritVector;
            // (#14332风主令) 新画的矢量图线框/曲线=最上层插入(非矢量线框
            // 保持活动层上方不动); 末尾插入既有层索引不变(多选恢复见下)
            bool topMost=vecLayer;
            int inserted=0;
            int baseIdx=-1;   // 首个新层索引(END插入路径)
            for(int ci=part.totalCurves;ci<curCount;ci++){
                if(!overlayCurveValid(curves[ci]))continue;
                // (#2820/#14009-3) 反相只保留曲线自身inverted标志(右键菜单/快捷键设置),
                // invertMode/Shift绘制反相已删除
                bool invertThis=curves[ci].inverted;
                Layer* nL = topMost
                    ? ctx.addLayerAt((int)ctx.layers.size(),
                                     vecLayer?nextVectorLayerName(ctx,true)
                                             :ctx.uniqueLayerName(_("线框")))
                    : ctx.addLayer(vecLayer?nextVectorLayerName(ctx,true)
                                           :ctx.uniqueLayerName(_("线框")));
                if(baseIdx<0)baseIdx=(int)ctx.layers.size()-1;
                inserted++;
                nL->isCurveLayer=true;
                nL->initEraseMask();
                nL->isVectorLayer=vecLayer;   // (#2820/#14015-2/#2920) 默认矢量图模式继承(与命名同源)
                // 保存锚点到图层: 单条曲线
                nL->curveAnchors.clear();
                nL->curveIsRect.clear();
                nL->curveInverted.clear();
                nL->curveOpen.clear();
                nL->curveStyles.clear();
                std::vector<Layer::CurvePt> singleCurve;
                for(const auto&a:curves[ci].anchors){
                    singleCurve.push_back({a.x,a.y});
                }
                nL->curveAnchors.push_back(std::move(singleCurve));
                nL->curveIsRect.push_back(curves[ci].isRect); // 矩形线框标志
                nL->curveInverted.push_back(invertThis); // 反相线框标志
                nL->curveOpen.push_back(curves[ci].open?1:0);  // (#2820) 非闭合曲线
                Layer::VectorStyle vst{};   // (#2820) 默认样式(后续面板调节)
                if(vecLayer){   // (#14072-2/#2920) 边线=当前画笔参数(矢量层必初始化, 无边线数据=纯蒙版不可见); 右键画=背景色(左键=前景色)
                    vst=vectorStyleFromBrush(ctx);
                    if(editorCurveDrawnWithRmb){
                        memcpy(vst.color,ctx.gradient.c2,4);
                        vst.opacity=ctx.gradient.c2[3]/255.f;
                    }
                }
                // (#2862) 绑定线框勾选时: 左键新画的线框、曲线默认绑定当前画笔
                // (右键画的不自动绑定, #14332风主令)
                if(vecLayer && ctx.brush.bindFrame && !editorCurveDrawnWithRmb)
                    vst.brushBound=true;
                nL->curveStyles.push_back(vst);
                // 同步inverted到曲线overlay (用于绘制颜色)
                curves[ci].inverted=invertThis;
            }
            // (#2735) 重建多选 = 原选中 ∪ 新建图层
            // addLayer内部会清多选并设activeLayerIdx=最后插入的图层(保留)
            if(inserted>0){
                ctx.multiSelectIndices.clear();
                if(topMost){
                    // (#14332) 末尾插入: 既有层索引不变, 多选=原选中∪新层, 活动层=最后新建
                    for(int idx:prevSel){
                        if(idx>=0&&idx<(int)ctx.layers.size())
                            ctx.multiSelectIndices.insert(idx);
                    }
                    for(int k=0;k<inserted;k++)
                        ctx.multiSelectIndices.insert(baseIdx+k);
                    ctx.activeLayerIdx=baseIdx+inserted-1;
                }else{
                    for(int idx:prevSel){
                        int shifted=idx+(idx>prevActive?inserted:0);
                        if(shifted>=0&&shifted<(int)ctx.layers.size())
                            ctx.multiSelectIndices.insert(shifted);
                    }
                    for(int k=1;k<=inserted;k++)
                        ctx.multiSelectIndices.insert(prevActive+k);
                    ctx.activeLayerIdx=prevActive+inserted; // 活动层=最后新建的线框层(必在集合内)
                }
                ctx.sanitizeSelection();                // (#2745) 插入后自愈(索引平移后的一致性)
            }
            // push延迟到本函数末尾mask重建后(pending机制), 保证快照中mask与锚点一致
            s_pendingCurveHistory=true;
            // (#2920) 建层后按层序重建overlay: 新层插入位置(非矢量线框=活动层
            // 上方, 矢量图线框=末尾)与overlay尾部追加序不一致时(非topMost插入
            // 必错位, topMost末尾插入巧合一致), overlay曲线序≠层序展开序 →
            // 下一帧锚点回写按层序映射张冠李戴: 新层锚点被既有曲线覆盖, 原矢量
            // 图线框层锚点被新曲线覆盖(右键画出矢量图线框+原矢量线框降级为
            // 非矢量)。层=权威, 走唯一重建入口(基线/蒙版内部同步, 与分离/
            // 截断/合并改层路径同模式)
            syncOverlayFromCurveLayers();
            part=curveParticipationInfo(ctx);
            curCount=(int)curves.size();
            } else if(curCount<part.totalCurves){
            // (#2759/#13506) 曲线减少(overlay删除了曲线): 按"锚点内容精确匹配"
            // 定位被删曲线并移除。编辑器内删除路径(删曲线/剪切/Ctrl+D清除选区)不改动
            // 其余曲线位置 → 匹配失败(锚点对不上=结构异常)时回退重建, 拒绝盲删。
            // (旧实现从顶部盲删 — 删除中间曲线时错删其他层)
            int oi=0;
            std::vector<std::pair<int,int>> removed;   // (层索引, 曲线索引)待移除
            bool cleanMatch=true;
            for(int li=0;li<(int)ctx.layers.size()&&cleanMatch;li++){
                const Layer*cl=ctx.layers[li].get();
                if(!cl||!cl->isCurveLayer||!curveLayerActive(ctx,li))continue;
                for(int ci=0;ci<(int)cl->curveAnchors.size();ci++){
                    const auto&lc=cl->curveAnchors[ci];
                    if(!layerCurveValid(cl,ci)){removed.push_back({li,ci});continue;} // 无效曲线一并清理
                    if(oi>=curCount){removed.push_back({li,ci});continue;}     // 层多出的=被删
                    const auto&oc=curves[oi];
                    bool match=(int)oc.anchors.size()==(int)lc.size();
                    if(match){
                        for(int ai=0;ai<(int)lc.size();ai++){
                            if(std::abs(lc[ai].x-oc.anchors[ai].x)>0.001f||
                               std::abs(lc[ai].y-oc.anchors[ai].y)>0.001f){match=false;break;}
                        }
                    }
                    if(match)oi++;
                    else removed.push_back({li,ci});
                }
            }
            if(oi!=curCount)cleanMatch=false;   // overlay有无法配对的曲线=结构异常
            if(!cleanMatch){
                // 层=权威, 重建overlay(拒绝盲删)
                syncOverlayFromCurveLayers();
            } else {
                bool aborted=false;
                // 逆序移除(索引不位移): 单有效曲线层删层(统一入口+删除保护),
                // 多曲线层删对应曲线; removed按(层,曲线)升序构建, 逆序安全
                for(int k=(int)removed.size()-1;k>=0;k--){
                    int rli=removed[k].first,rci=removed[k].second;
                    Layer*cl=ctx.layers[rli].get();
                    if(!cl){aborted=true;break;}
                    int validCurves=0;
                    for(size_t ci=0;ci<cl->curveAnchors.size();ci++)if(layerCurveValid(cl,ci))validCurves++;  // (#2820) open口径
                    if(validCurves<=1){
                        // (#2745) 走统一删除入口: 多选索引fixup+活动层修正+sanitize
                        // (#2749) 被未应用调色范围链接的线框图层拒绝删除: toast + overlay曲线复原
                        // (合并吸收场景由editorApplyCurveMergeResult直接落地并转移关联)
                        bool linked=ctx.layerLinkedByAdjust(rli);
                        if(!ctx.deleteLayer(rli)){
                            char tmsg[256];
                            snprintf(tmsg,sizeof tmsg,
                                linked?_("已关联图层%s，无法删除"):_("该图层已锁定，无法删除"),
                                cl->name.c_str());
                            // (#2893) 图层名动态 → 稳定身份键
                            g_viewer.showToast(tmsg, g_config.toastDuration,
                                kToastColDefault, linked ? "已关联图层，无法删除"
                                                          : "该图层已锁定，无法删除");
                            aborted=true;break;
                        }
                    } else {
                        cl->curveAnchors.erase(cl->curveAnchors.begin()+rci);
                        if(rci<(int)cl->curveIsRect.size())cl->curveIsRect.erase(cl->curveIsRect.begin()+rci);
                        if(rci<(int)cl->curveInverted.size())cl->curveInverted.erase(cl->curveInverted.begin()+rci);
                        // (#2820) 非闭合标记/样式随曲线一起移除(保持与锚点一一对应)
                        if(rci<(int)cl->curveOpen.size())cl->curveOpen.erase(cl->curveOpen.begin()+rci);
                        if(rci<(int)cl->curveStyles.size())cl->curveStyles.erase(cl->curveStyles.begin()+rci);
                    }
                }
                if(aborted){
                    syncOverlayFromCurveLayers();   // 删除被拒: 曲线写回overlay, 数量重新一致
                } else {
                    ctx.markDirty();
                    s_curveMaskDirty=true; // 曲线删除 → mask需要重建
                    // push延迟到本函数末尾mask重建后(pending机制), 保证快照一致
                    s_pendingCurveHistory=true;
                }
            }
            // (#2759) 删除/回退后结构基线更新
            part=curveParticipationInfo(ctx);
            s_prevPartSig=part.sig;
            s_prevPartTotal=part.totalCurves;
            s_lastTotalCurves=part.totalCurves;
            curCount=(int)curves.size();
            } else {
                // 数量一致: 基线刷新
                s_prevPartSig=part.sig;
                s_prevPartTotal=part.totalCurves;
                s_lastTotalCurves=part.totalCurves;
            }
        } else if(dragging&&part.sig!=s_prevPartSig){
            // 拖拽中参与集被外部改变(罕见): 映射不可信, 本帧跳过锚点回写,
            // 拖拽结束后下一帧由上方结构对账强制重建
            mapTrusted=false;
        }

        // (#2759) 对账可能增删/重建/恢复了图层 → 刷新curve层索引表
        // (锚点回写与曲线清空检测使用; 旧索引在删层后会越界)
        curveLayers.clear();
        for(int li=0;li<(int)ctx.layers.size();li++)
            if(ctx.layers[li]&&ctx.layers[li]->isCurveLayer)curveLayers.push_back(li);

        // 每帧: 同步overlay曲线→curve图层锚点(检测用户拖拽编辑)
        // overlay曲线与图层曲线的映射: 按参与层(visible||选中)顺序展开 (#2756)
        // (#2759) mapTrusted=结构对账确认映射可信(参与集外部变化未重建时跳过回写)
        if(!g_overlay.isDrawing&&mapTrusted){
            int overlayIdx=0;
            for(int li:curveLayers){
                if(!curveLayerActive(ctx,li))continue;
                Layer* cl=ctx.layers[li].get();
                for(int ci=0;ci<(int)cl->curveAnchors.size()&&overlayIdx<curCount;ci++){
                    // (#2759) <3锚点的层曲线不占overlay位(与展开口径一致, 防映射错位)
                    if(!layerCurveValid(cl,ci))continue;   // (#2820) open口径
                    const auto&overlayCurve=curves[overlayIdx];
                    auto&layerCurve=cl->curveAnchors[ci];
                    overlayIdx++;
                    // 检测锚点变化
                    bool changed=(int)layerCurve.size()!=(int)overlayCurve.anchors.size();
                    if(!changed){
                        for(int ai=0;ai<(int)overlayCurve.anchors.size();ai++){
                            if(std::abs(layerCurve[ai].x-overlayCurve.anchors[ai].x)>0.0001f||
                               std::abs(layerCurve[ai].y-overlayCurve.anchors[ai].y)>0.0001f){
                                changed=true;break;
                            }
                        }
                    }
                    if(changed){
                        // (#3039 X13) SVG旁路置_dirty: 锚点被编辑(拖拽/变形/
                        // D删点/A加点经overlay回写) → D token原文失效
                        cl->svgBypassDirty(ci);
                        // (#2735任务4) Ctrl按下: 锚点变形纯GPU同步变换所有选中
                        // 非锁定像素图层的线框范围内像素内容(拖控制点=逐像素MLS,
                        // 线框移动/旋转/缩放=全锚点相似快路径; 单pass shader)
                        if(ctrl){
                            bool sameBase=s_warp.active&&s_warp.curveLayer==cl&&
                                s_warp.curveIdx==ci&&
                                s_warp.anchorCount==overlayCurve.anchors.size();
                            if(!sameBase){
                                // 新会话/换曲线/锚点数变化: 基线=变化前的图层锚点
                                std::vector<Layer::CurvePt> src;
                                src.reserve(layerCurve.size());
                                for(const auto&pt:layerCurve)src.push_back({pt.x,pt.y});
                                curveWarpSessionBegin(cl,ci,src,overlayCurve.isRect,platformGetTime());
                            }
                            if(s_warp.active&&s_warp.anchorCount==overlayCurve.anchors.size()){
                                int cw=ctx.canvasW,ch=ctx.canvasH;
                                size_t n=s_warp.anchorCount;
                                static thread_local std::vector<float> dstA,polyNew;
                                dstA.clear();polyNew.clear();
                                dstA.reserve(n*2);polyNew.reserve(n*16);
                                for(const auto&a:overlayCurve.anchors){
                                    dstA.push_back(a.x*cw);dstA.push_back(a.y*ch);
                                }
                                // 复数式Procrustes相似拟合(与shader warpInv语义一致):
                                // 全锚点一致刚体(移动/旋转/缩放)=精确快路径, 否则MLS
                                float cSx=0,cSy=0,cDx=0,cDy=0;
                                for(size_t i=0;i<n;i++){
                                    cSx+=s_warp.srcAnchors[i*2];cSy+=s_warp.srcAnchors[i*2+1];
                                    cDx+=dstA[i*2];cDy+=dstA[i*2+1];
                                }
                                float invN=1.f/(float)n;
                                cSx*=invN;cSy*=invN;cDx*=invN;cDy*=invN;
                                float zr=0,zi=0,ss=0;
                                for(size_t i=0;i<n;i++){
                                    float sxp=s_warp.srcAnchors[i*2]-cSx,syp=s_warp.srcAnchors[i*2+1]-cSy;
                                    float dxp=dstA[i*2]-cDx,dyp=dstA[i*2+1]-cDy;
                                    zr+=sxp*dxp+syp*dyp; zi+=syp*dxp-sxp*dyp; ss+=sxp*sxp+syp*syp;
                                }
                                float simK=0,simC=1,simS=0;bool useSim=false;
                                if(ss>1e-6f){
                                    simK=std::sqrt(zr*zr+zi*zi)/ss;
                                    if(simK>1e-3f&&simK<1e3f){
                                        float ang=std::atan2(-zi,zr);
                                        simC=std::cos(ang);simS=std::sin(ang);
                                        useSim=true;
                                        float worst=0;
                                        for(size_t i=0;i<n;i++){
                                            float sxp=s_warp.srcAnchors[i*2]-cSx,syp=s_warp.srcAnchors[i*2+1]-cSy;
                                            float px=cDx+simK*(simC*sxp-simS*syp);
                                            float py=cDy+simK*(simS*sxp+simC*syp);
                                            worst=std::max(worst,std::max(std::abs(px-dstA[i*2]),std::abs(py-dstA[i*2+1])));
                                        }
                                        if(worst>=0.5f)useSim=false;
                                    }
                                }
                                std::vector<ImVec2> newA;
                                newA.reserve(n);
                                for(const auto&a:overlayCurve.anchors)newA.push_back({a.x,a.y});
                                std::vector<ImVec2> sampled=sampleClosedCurve(newA,8,overlayCurve.isRect);
                                for(auto&q:sampled){polyNew.push_back(q.x*cw);polyNew.push_back(q.y*ch);}
                                // 浮动副本bbox=新多边形采样点范围(scissor=副本RT写入区)
                                float minX=1e30f,minY=1e30f,maxX=-1e30f,maxY=-1e30f;
                                for(size_t i=0;i+1<polyNew.size();i+=2){
                                    minX=std::min(minX,polyNew[i]);maxX=std::max(maxX,polyNew[i]);
                                    minY=std::min(minY,polyNew[i+1]);maxY=std::max(maxY,polyNew[i+1]);
                                }
                                // 合并/回读union bbox=新旧多边形并集(旧区空洞+落位区)
                                float uMinX=minX,uMinY=minY,uMaxX=maxX,uMaxY=maxY;
                                for(size_t i=0;i+1<s_warp.polyOld.size();i+=2){
                                    uMinX=std::min(uMinX,s_warp.polyOld[i]);uMaxX=std::max(uMaxX,s_warp.polyOld[i]);
                                    uMinY=std::min(uMinY,s_warp.polyOld[i+1]);uMaxY=std::max(uMaxY,s_warp.polyOld[i+1]);
                                }
                                float margin=4.f+ctx.selectionFeather;
                                int bx0=std::max(0,(int)std::floor(uMinX-margin));
                                int by0=std::max(0,(int)std::floor(uMinY-margin));
                                int bx1=std::min(cw-1,(int)std::ceil(uMaxX+margin));
                                int by1=std::min(ch-1,(int)std::ceil(uMaxY+margin));
                                int fx0c=std::max(0,(int)std::floor(minX-margin));
                                int fy0c=std::max(0,(int)std::floor(minY-margin));
                                int fx1c=std::min(cw-1,(int)std::ceil(maxX+margin));
                                int fy1c=std::min(ch-1,(int)std::ceil(maxY+margin));
                                // 副本scissor/脏区=新旧位置并集: 旧位置必须被覆盖写
                                // 透明(清上一帧副本), 否则编辑期间旧位置显示残留
                                int d0x=fx0c,d0y=fy0c,d1x=fx1c,d1y=fy1c;
                                if(s_warp.fbx1>=s_warp.fbx0){
                                    d0x=std::min(d0x,s_warp.fbx0);d0y=std::min(d0y,s_warp.fby0);
                                    d1x=std::max(d1x,s_warp.fbx1);d1y=std::max(d1y,s_warp.fby1);
                                }
                                render::Backend::WarpParams wp;
                                wp.srcAnchors=s_warp.srcAnchors.data();
                                wp.dstAnchors=dstA.data();
                                wp.polyOld=s_warp.polyOld.data();
                                wp.polyNew=polyNew.data();
                                wp.anchorCount=(int)n;
                                wp.polyCount=(int)sampled.size();
                                wp.feather=ctx.selectionFeather;
                                wp.useSim=useSim?1:0;
                                wp.simCSx=cSx;wp.simCSy=cSy;wp.simCDx=cDx;wp.simCDy=cDy;
                                wp.simK=simK;wp.simCosA=simC;wp.simSinA=simS;
                                wp.mode=0;   // 浮动副本: 只放变形内容, 原图层零写入
                                bool any=false;
                                for(size_t t=0;t<s_warp.targets.size()&&t<s_warp.snapTex.size()&&t<s_warp.floatTex.size();t++){
                                    Layer* L=s_warp.targets[t];
                                    if(!L||L->texHandle==0)continue;
                                    memcpy(wp.l2c,s_warp.l2c[t].data(),sizeof(wp.l2c));
                                    memcpy(wp.c2l,s_warp.c2l[t].data(),sizeof(wp.c2l));
                                    wp.texW=L->w;wp.texH=L->h;
                                    // scissor=新旧位置并集bbox→图层本地包络
                                    float lx0,ly0,lx1,ly1;
                                    canvasToLayerLocal(L,(float)d0x,(float)d0y,lx0,ly0);
                                    canvasToLayerLocal(L,(float)d1x,(float)d1y,lx1,ly1);
                                    wp.sx=(int)std::floor(std::min(lx0,lx1))-1;
                                    wp.sy=(int)std::floor(std::min(ly0,ly1))-1;
                                    wp.sw=(int)std::ceil(std::max(lx0,lx1))-wp.sx+2;
                                    wp.sh=(int)std::ceil(std::max(ly0,ly1))-wp.sy+2;
                                    if(render::g_backend->paintWarp(s_warp.floatTex[t],s_warp.snapTex[t],wp)){
                                        any=true;
                                    }
                                }
                                if(any){
                                    // 缓存最后变形帧参数(松开Ctrl时mode1合并复用)
                                    s_warp.dstA=dstA;
                                    s_warp.polyNew=polyNew;
                                    s_warp.useSimFlag=wp.useSim;
                                    s_warp.simCSx=cSx;s_warp.simCSy=cSy;
                                    s_warp.simCDx=cDx;s_warp.simCDy=cDy;
                                    s_warp.simK=simK;s_warp.simC=simC;s_warp.simS=simS;
                                    s_warp.featherPx=ctx.selectionFeather;
                                    s_warp.warped=true;
                                    if(s_warp.bx1<s_warp.bx0){s_warp.bx0=bx0;s_warp.by0=by0;s_warp.bx1=bx1;s_warp.by1=by1;}
                                    else{
                                        s_warp.bx0=std::min(s_warp.bx0,bx0);s_warp.by0=std::min(s_warp.by0,by0);
                                        s_warp.bx1=std::max(s_warp.bx1,bx1);s_warp.by1=std::max(s_warp.by1,by1);
                                    }
                                    // 显示脏区=新旧位置并集(旧位置清残留+新位置上屏)
                                    ctx.markSceneDirtyCanvasRect(d0x,d0y,d1x,d1y);
                                    s_warp.fbx0=fx0c;s_warp.fby0=fy0c;s_warp.fbx1=fx1c;s_warp.fby1=fy1c;
                                }
                                s_warp.lastWarpT=platformGetTime();
                            }
                        }
                         // (#14702) overlay锚点无压力字段(BezierCurve::anchors=ImVec2,
                         // curve.h:57), 回写须保留图层原压力(喷枪浓度当量/压感),
                         // 否则点击选中/拖拽/滚轮缩放一次即全部归1=浓度严重丢失变浅
                         // (#14733) X去重/布尔重构场景锚点重排/增删: 索引对位
                         // 错位(压力张冠李戴/新交点全1)→先按位置容差匹配原锚
                         // 压力(保留锚浓度不丢), 失配(拖拽位置变化)退索引对位
                         std::vector<float> oldPx,oldPy,oldPr;
                         oldPx.reserve(layerCurve.size());
                         oldPy.reserve(layerCurve.size());
                         oldPr.reserve(layerCurve.size());
                         for(const auto&pt:layerCurve){
                             oldPx.push_back(pt.x);oldPy.push_back(pt.y);
                             oldPr.push_back(pt.pressure);
                         }
                         layerCurve.clear();
                         for(size_t ai=0;ai<overlayCurve.anchors.size();ai++){
                             float x=overlayCurve.anchors[ai].x,
                                   y=overlayCurve.anchors[ai].y;
                             float pr=-1.f;
                             for(size_t oi=0;oi<oldPr.size();oi++){
                                 if(std::abs(oldPx[oi]-x)<=0.001f&&
                                    std::abs(oldPy[oi]-y)<=0.001f){
                                     pr=oldPr[oi];break;
                                 }
                             }
                             if(pr<0.f)pr=(ai<oldPr.size())?oldPr[ai]:1.f;
                             layerCurve.push_back({x,y,pr});
                         }
                        s_curveMaskDirty=true; // 锚点变化 → mask需要重建
                        ctx.markDirty();       // (#14072-5) 锚点变化须标脏: 退出编辑提示保存
                    }
                    // 同步矩形线框标志(undo/redo后或曲线类型变化)
                    bool layerIsRect=(ci<(int)cl->curveIsRect.size())?cl->curveIsRect[ci]:false;
                    if(layerIsRect!=overlayCurve.isRect){
                        if(ci<(int)cl->curveIsRect.size())cl->curveIsRect[ci]=overlayCurve.isRect;
                        else cl->curveIsRect.push_back(overlayCurve.isRect);
                        s_curveMaskDirty=true;
                        ctx.markDirty();       // (#14072-5) 线框属性变化标脏
                    }
                    // 同步反相线框标志
                    bool layerIsInverted=(ci<(int)cl->curveInverted.size())?cl->curveInverted[ci]:false;
                    if(layerIsInverted!=overlayCurve.inverted){
                        if(ci<(int)cl->curveInverted.size())cl->curveInverted[ci]=overlayCurve.inverted;
                        else cl->curveInverted.push_back(overlayCurve.inverted);
                        s_curveMaskDirty=true;
                        ctx.markDirty();       // (#14072-5) 线框属性变化标脏
                    }
                    // (#2820/#13997) 同步非闭合标志(影响限制范围与矢量绘制形态)
                    bool layerIsOpen=(ci<(int)cl->curveOpen.size())?(cl->curveOpen[ci]!=0):false;
                    if(layerIsOpen!=overlayCurve.open){
                        if(ci<(int)cl->curveOpen.size())cl->curveOpen[ci]=overlayCurve.open?1:0;
                        else cl->curveOpen.push_back(overlayCurve.open?1:0);
                        s_curveMaskDirty=true;
                        ctx.markDirty();       // (#14072-5) 线框属性变化标脏
                    }
                }
            }
        }
        
        // (#2921) 矢量图图层隐式蒙版对账: 渲染输入签名(锚点/样式/渐变/反相等)
        // 与蒙版生成签名不等 → 置脏走rebuildCurveMasksFromAnchors重建
        // (样式编辑等未显式置脏的路径由此兜底; 笔迹live期间锚点未终化不比对)
        if(!g_overlay.isDrawing){
            for(auto&lyr:ctx.layers){
                if(!lyr||!lyr->isCurveLayer||!lyr->isVectorLayer||lyr->isTextMask)continue;
                if(!layerOnDisplayPage(ctx,lyr.get()))continue;   // (#14960) 非显示层已释放, 不参与对账
                if(!groupOnDisplay(ctx,lyr.get()))continue;       // (#15184) 组隐藏层同已释放口径
                uint64_t vsig=layerVectorSignature(*lyr);
                uint64_t fsig=(uint64_t)(int)std::lround(ctx.selectionFeather*64.f);
                if(lyr->maskVecSig!=(vsig^(fsig*0x9E3779B97F4A7C15ull))){
                    s_curveMaskDirty=true;
                    break;
                }
            }
        }
        // 只在mask脏时才重新生成 (锚点→eraseMask+编辑选区, 实现见
        // rebuildCurveMasksFromAnchors; 画布锚点拖动路径经此消费)
        if(s_curveMaskDirty&&!g_overlay.isDrawing){
            s_curveMaskDirty=false;
            rebuildCurveMasksFromAnchors();
        }
        
        // 曲线全部清空的过渡帧(上帧还有曲线): 清除曲线派生选区一次。
        // 常驻每帧清除会误删像素选区(魔术棒/Ctrl+右键矩形/rpc select —
        // 无曲线时选区与曲线无关, 选区复制/剪切依赖其存活);
        // 可见性切换/曲线删除路径由上方s_curveMaskDirty重建块即时更新选区。
        if(curCount==0&&curveLayers.empty()&&s_lastTotalCurves>0){
            if(ctx.selection.hasSelection())ctx.selection.clear();
        }
        // (#2759) 仅刷新计数; s_prevPartSig基线不动(拖拽中延迟的参与集变化
        // 需保留到拖拽结束后由结构对账强制重建, 此处不可覆盖吞掉)
        s_lastTotalCurves=part.totalCurves;

        // ── 待push曲线历史消费 ──
        // 控制点拖拽释放/菜单增删控制点/曲线增删/菜单曲线操作后:
        // 此处锚点已回写图层、mask已重建, 数据完全一致 → push到统一历史
        // (undo/redo同时恢复图层+overlay曲线)
        // 拖拽进行中(还没释放)不push; 正在绘制新曲线不push(等finalize)
        // (#2735任务4) Ctrl变形的GPU结果回读未落地前不push(快照须含变形像素),
        // s_pendingStrokes在飞期间保持pending, 落地帧(editorPollPendingStrokes)后放行
        if(s_pendingCurveHistory&&!g_overlay.isDraggingPoint&&!g_overlay.isDraggingCurve&&!g_overlay.isDrawing&&s_pendingStrokes.empty()){
            s_pendingCurveHistory=false;
            ctx.markDirty();      // (#14072-5风主令) 曲线/线框结构变化(画/删/剪切/粘贴/层级)标脏
            pushHistorySnapshot();
        }
        // (#2830第九批风主令) 进入编辑模式清除dirty标记: 布防后加载完成的
        // 前几帧统一清(加载期对账/蒙版重建/锚点回写等置脏=初始化不算修改)
        if(s_enterDirtyClearArmed>0&&ctx.canvasW>0&&!ctx.layers.empty()&&
           !g_overlay.isDraggingPoint&&!g_overlay.isDraggingCurve&&!g_overlay.isDrawing){
            ctx.backupDirty=false;
            ctx.dirtyCount=0;
            s_enterDirtyClearArmed--;
        }
    }

    // Ctrl+右键 = 矩形选区 (编辑器自己的功能)
    // 右键功能执行已在上面处理(s_rmbActive映射到lDown/lClick/lRel)
    // (#2878) Curve右键功能: 像素/非画笔工具=overlay线框链(input_handler);
    // 矢量图勾选+画笔=矢量图线框(上面rmb→lmb映射, 与左键同一条渲染链)
    // (#2895/#14685风主令) 矢量图勾选+画笔+右键功能=线框时 Ctrl+右键归**矩形
    // 矢量线框笔画**(与画线框Ctrl矩形同语义, 笔迹=当前画笔参数), 不触发选区
    if(rClick&&onImage&&ctrl&&!vecRmb){s_rmbDrag=true;s_rmbSx=cx;s_rmbSy=cy;s_rmbMoved=false;}
    if(rDown&&s_rmbDrag&&ctrl){
        float ddx=cx-s_rmbSx,ddy=cy-s_rmbSy;
        if(ddx*ddx+ddy*ddy>25)s_rmbMoved=true;
        if(s_rmbMoved) selectRect(ctx.selection,ctx.canvasW,ctx.canvasH,s_rmbSx,s_rmbSy,cx,cy,ctx.selectionFeather);
    }
    if(rRel&&s_rmbDrag&&ctrl){
        s_rmbDrag=false;
        if(s_rmbMoved&&ctx.selection.hasSelection())pushHistorySnapshot();
    }
    // 右键单击(非拖动)=弹菜单/取色
    if(rRel&&!s_rmbDrag&&!ctrl&&!s_rmbMoved){
        // 仅在未拖动时弹出
        if(!g_overlay.isDrawing&&ctx.currentTool!=Tool::Eyedropper&&onImage){
            // 右键菜单由input_handler触发,这里不重复
        }
    }
    if(s_rmbDrag&&ctrl){ctx.currentTool=actualTool;return;} // Ctrl矩形选区时阻塞其他工具

    // 贝塞尔曲线控制点拖拽中: 阻塞所有编辑工具，避免画笔/橡皮/取色/填充等误触发
    if(g_overlay.isDraggingPoint||g_overlay.isDraggingCurve) {
        // 仅处理释放逻辑
        if(lRel){
            s_paint.painting=false; s_paint.gpuActive=false; s_paint.gpuLayer=nullptr;
            s_sel.sel=false;
            s_grad.drag=false;
            editorVectorGradientCancel();   // (#2820/#14009-3) 释放取消渐变填充拖拽
            // 控制点拖拽结束: 记录到统一历史(同时快照图层+曲线)
            // (per-frame sync在handleCanvasInteraction之后由renderRightPanel执行,
            //  因此这里置pending, 由sync回写锚点后统一push, 保证快照一致)
            s_pendingCurveHistory=true;
        }
        ctx.currentTool=actualTool;
        return;
    }

    // 左键点击在贝塞尔控制点上时: 也阻塞编辑工具 (让input_handler接管控制点拖拽)
    bool onBezierAnchor=false;
    if(g_overlay.visible&&lDown) {
        float dispW=v.baseW*v.scale, dispH=v.baseH*v.scale;
        float ccx=v.screenW*0.5f+v.offsetX, ccy=v.screenH*0.5f+v.offsetY;
        int ci,ai;
        if(findNearestAnchor(mx,my,ccx,ccy,dispW,dispH,
                             editor::editorOverlayRotDeg(),
                             g_config.bezierHandleRadius,ci,ai,
                             editor::editorOverlayFlipH()))
            onBezierAnchor=true;
    }
    if(onBezierAnchor) {
        if(lRel){s_paint.painting=false;s_paint.gpuActive=false;s_paint.gpuLayer=nullptr;s_paint.gpuLayers.clear();s_sel.sel=false;s_grad.drag=false;editorVectorGradientCancel();}
        ctx.currentTool=actualTool;
        return;
    }

    // (#14072-2) LMB按下命中锚点(input_handler消费: 绑定切换/锚点拖拽):
    // latch到释放 — 锚点按下的整个按住期间编辑工具不起笔迹(锚点外按下
    // 才进入画笔/橡皮流程)
    bool anchorConsumedNow=editorAnchorLmbConsumedRead();   // 读后即清(每帧)
    if(lClick) s_lmbAnchorPress=anchorConsumedNow;
    if(lRel) s_lmbAnchorPress=false;
    if(s_lmbAnchorPress){
        if(lRel){s_paint.painting=false;s_paint.gpuActive=false;s_paint.gpuLayer=nullptr;s_paint.gpuLayers.clear();}
        ctx.currentTool=actualTool;
        return;
    }

    // (#2951) 点击文本框优先消费(风主实测返工②: 直接点文字即获焦可打字, 不强求
    // 先手选文本工具; 修"点击响应混乱/错误切换图层"): 左键命中已有文本框 →
    // 本帧点击归文本编辑所有(其他工具不再响应该点击), 自动激活文本工具(面板
    // 参数区随 currentTool 即切"文本"页)+建立 focusTextItem+同步参数到面板。
    // **图层选中集/活动层不动**(风主断言: 点击文本→图层选中不变); Alt 点击
    // 让位既有 Alt 整体移动语义; 右键映射(s_rmbActiveTool)不抢。
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && onImage &&
        ctx.currentTool != Tool::Text && s_rmbActiveTool == Tool::None &&
        !ImGui::GetIO().KeyAlt) {
        int hl = -1, hi = -1;
        const float tolC = std::max(2.f, 8.f / std::max(0.05f, g_viewer.scale));
        if (textHitAny(ctx, cx, cy, tolC, hl, hi)) {
            Layer* tl = ctx.layers[hl].get();
            if (tl && !tl->locked) {
                textParamsFromItem(ctx, tl->textItems[hi]);
                ctx.textParams.focusLayer = hl;
                ctx.textParams.focusItem = hi;
                ctx.currentTool = actualTool = Tool::Text;   // 自动激活文本工具(面板切"文本"页)
                // ⚠actualTool 同步改: 函数末尾统一恢复(ctx.currentTool=actualTool,
                // :9766 右键映射语义)会把仅改 currentTool 的激活撤销(实测 tool 回 brush
                // → Text case 不进 → tick 不消费 InputQueueCharacters = 按键无响应)
                g_viewer.needsUpdate = true;
                // 同帧继续进下方 switch → Tool::Text case 处理该点击(体内=聚焦)
            }
        }
    }

    // (#2952 R5) 非文本工具兜底: 画布直编 IME 关闭(工具经面板/RPC 切换时 tick/
    // drawCaret 不再运行, 状态跃迁只发生一次)
    if (ctx.currentTool != Tool::Text) imeTextEditSet(false);

    switch(ctx.currentTool){
    case Tool::Brush:{
        // (#14072-2) 绑定线框模式: 左键在锚点上=绑定切换(input_handler拦截+
        // 上方onBezierAnchor早退阻断笔迹); 锚点外按下=正常画笔流程(不再全阻断)
        // (#14072-5) Shift+左键=矢量渐变填充(固定功能): 不起新笔迹
        // (进行中笔迹不受影响, Shift中途按下不中断收尾)
        if(!s_paint.painting&&ImGui::GetIO().KeyShift)
            break;
        // (#2830/#14078/#2878/#14591/#14597风主令) 矢量图模式: 绘画阶段矢量
        // 图渲染 — 全部组(≥2px采样, 只追加+CR样条局部性=已画完段渲染逐帧
        // 恒定零变化)→renderVectorCurvesToRT直渲vectorTex(与收尾/编辑/看图
        // 同一条矢量渲染代码); 释放=editorFinishVectorStroke按同一份组序列
        // 执行控制点合并(#2896: 密集组→稀疏贝塞尔锚点), 向下合并
        // (#2895/#14685风主令) Ctrl+右键矢量线框=矩形笔画: Ctrl不得落入像素
        // 擦除分支, 仍走矢量实时渲染链(笔迹=当前画笔参数)
        bool rmbWireStroke=(s_rmbPaint&&s_rightClickTool==Tool::Curve);
        if(ctx.brush.vectorMode&&(!ctrl||rmbWireStroke)){
            float radius=ctx.brush.size*0.5f;
            int brushShape=(int)ctx.brush.shape;
            auto dirtyStroke=[&](){   // 笔画bbox脏区(渲染内容上屏)
                if(s_strokeBoundsValid)
                    ctx.markSceneDirtyCanvasRect((int)std::floor(s_strokeMinX),
                                                 (int)std::floor(s_strokeMinY),
                                                 (int)std::ceil(s_strokeMaxX),
                                                 (int)std::ceil(s_strokeMaxY));
            };
            if(lDown&&inCanvas){
                if(!s_paint.painting){
                    Layer* nl=editorBeginVectorStrokeLayer();
                    if(!nl)break;
                    s_paint.painting=true; s_paint.lx=cx; s_paint.ly=cy;
                    s_paint.gpuLayers={nl};              // 新图层承载笔迹(画完合并)
                    s_paint.clipTex=render::INVALID_TEX; // 新层不受范围蒙版限制
                    s_paint.group=++s_strokeGroupCtr;
                    s_paint.gpuActive=true; s_paint.gpuLayer=nl;
                    s_paint.gpuErase=false; s_paint.gpuLX=cx; s_paint.gpuLY=cy;
                    strokeBoundsBegin();
                    s_vecStroke.active=true;
                    s_vecStroke.layer=nl;
                    s_vecStroke.rmb=s_rmbPaint;   // (#14072-2) 右键→收尾自动绑定
                    // (#2895/#14683风主令) 右键功能=线框的矢量笔画: 收尾按线框
                    // 口径终化(闭合+圆/椭圆识别, 压力仍承载); Ctrl起笔=矩形线框
                    // (#14685), Alt起笔=非闭合曲线; 左键/RPC=首尾相接自动判定
                    s_vecStroke.closeMode=(s_rmbPaint&&s_rightClickTool==Tool::Curve)
                                          ?(ImGui::GetIO().KeyCtrl?3:(ImGui::GetIO().KeyAlt?2:1)):0;
                    s_vecStroke.startT=ImGui::GetTime();
                    s_vecStroke.rx0=s_vecStroke.rx1=cx;   // (#2895) 矩形起笔点
                    s_vecStroke.ry0=s_vecStroke.ry1=cy;
                    s_vecStroke.pts.clear();
                    s_vecStroke.pts.push_back({cx,cy,editorPenPressure()});
                    s_vecStroke.idleT=0.f;
                    // (#14591/#14597) 组序列初始化+实时渲染样式(起笔定色)
                    s_vecStroke.grps.clear();
                    s_vecStroke.liveSt=vectorStyleFromBrush(ctx);
                    if(s_rmbPaint){
                        memcpy(s_vecStroke.liveSt.color,ctx.gradient.c2,4);
                        s_vecStroke.liveSt.opacity=ctx.gradient.c2[3]/255.f;
                    }
                    // (#14591) 首组→实时渲染(单组退化, 起笔即矢量渲染,
                    // 全程唯一组序列渲染链; 喷枪起笔停留浓度实时渐浓可见)
                    vecStrokeAddGrp(s_vecStroke.grps,cx,cy,editorPenPressure());
                    strokeBoundsAdd(cx,cy,radius);
                    editorRenderLiveStroke();
                    dirtyStroke();
                } else if(s_paint.gpuActive){
                    // 笔迹点采样: ≥2px屏幕像素(同画线框sampleDrawPoint口径)
                    bool addedPt=false;
                    float thr=2.0f/g_viewer.scale; thr*=thr;
                    const auto& last=s_vecStroke.pts.back();
                    float dx=cx-last.x,dy=cy-last.y;
                    if(dx*dx+dy*dy>=thr){
                        float press=editorPenPressure();
                        s_vecStroke.pts.push_back({cx,cy,press});
                        vecStrokeAddGrp(s_vecStroke.grps,cx,cy,press);
                        // (#14591) 实时矢量渲染(在线锚点单调延伸)
                        editorRenderLiveStroke();
                        dirtyStroke();
                        strokeBoundsAdd(last.x,last.y,radius);
                        strokeBoundsAdd(cx,cy,radius);
                        addedPt=true;
                    }
                    // (#14519) 喷枪定时控制点: 静止(无新采样点)时按1/30s在
                    // 当前位置添加重复控制点=叠加单元(组压力=叠加次数,
                    // 实时渲染浓度渐变可见); 压感笔静止点压力=当前笔压
                    if(brushShape==2){
                        if(addedPt)s_vecStroke.idleT=0.f;
                        else{
                            s_vecStroke.idleT+=ImGui::GetIO().DeltaTime;
                            const float kIdle=1.f/30.f;
                            float mx2,my2;
                            screenToCanvas(ImGui::GetIO().MousePos.x,
                                           ImGui::GetIO().MousePos.y,mx2,my2);
                            int nIdle=0;
                            while(s_vecStroke.idleT>=kIdle&&nIdle<10){
                                s_vecStroke.idleT-=kIdle;
                                nIdle++;
                                float press=editorPenPressure();
                                s_vecStroke.pts.push_back({mx2,my2,press});
                                vecStrokeAddGrp(s_vecStroke.grps,mx2,my2,press);
                                strokeBoundsAdd(mx2,my2,radius);
                            }
                            if(nIdle>0){
                                editorRenderLiveStroke();
                                dirtyStroke();
                            }
                        }
                    }
                    // (#2895/#14687风主令) Ctrl矩形线框: 拖动过程实时渲染=起笔点
                    // 到当前点的矩形(大小随拖动改变, 不受2px采样阈值限制)
                    if(s_vecStroke.closeMode==3){
                        s_vecStroke.rx1=cx; s_vecStroke.ry1=cy;
                        strokeBoundsAdd(cx,cy,radius);
                        strokeBoundsAdd(s_vecStroke.rx0,s_vecStroke.ry0,radius);
                        editorRenderLiveStroke();
                        dirtyStroke();
                    }
                    s_paint.gpuLX=cx; s_paint.gpuLY=cy;
                    s_paint.lx=cx; s_paint.ly=cy;
                }
            }
            if(lRel&&s_paint.painting){
                s_paint.painting=false; s_paint.gpuActive=false; s_paint.gpuLayer=nullptr;
                Layer* sl=s_vecStroke.layer;
                s_vecStroke.active=false;
                // 释放点=精确尾锚点(同画线框#14009-7口径); 与最后采样点
                // 同位置=松手不叠加(#14578: 释放点无条件计入=终点浓度多
                // 计1基=起终点莫名加亮), 不计入笔迹
                float ex2,ey2;screenToCanvas(ImGui::GetIO().MousePos.x,
                                             ImGui::GetIO().MousePos.y,ex2,ey2);
                // (#2895/#14687风主令) 矩形线框: 释放点=矩形对角点(与实时渲染同输入)
                if(s_vecStroke.closeMode==3){ s_vecStroke.rx1=ex2; s_vecStroke.ry1=ey2; }
                const auto& lastPt=s_vecStroke.pts.back();
                float rdx=ex2-lastPt.x, rdy=ey2-lastPt.y;
                if(rdx*rdx+rdy*rdy>1e-6f){
                    s_vecStroke.pts.push_back({ex2,ey2,editorPenPressure()});
                    vecStrokeAddGrp(s_vecStroke.grps,ex2,ey2,editorPenPressure());
                    strokeBoundsAdd(ex2,ey2,radius);
                }
                // (#14591) 最终实时矢量渲染(全部组=最终渲染输入; vs.layer此时
                // 仍持有, 渲染后才置空=最终渲染必执行); 收尾按这份采样执行
                // 控制点合并(editorFinishVectorStroke→vecStrokeMergeAnchors)
                editorRenderLiveStroke();
                dirtyStroke();
                s_vecStroke.layer=nullptr;
                std::vector<std::pair<float,float>> pts;
                std::vector<float> pressures;
                pts.reserve(s_vecStroke.pts.size());
                pressures.reserve(s_vecStroke.pts.size());
                for(const auto&p:s_vecStroke.pts){pts.push_back({p.x,p.y});pressures.push_back(p.p);}
                s_vecStroke.pts.clear();
                bool useBg=s_vecStroke.rmb;   // (#14072-2) 右键笔画=背景色边线
                s_vecStroke.rmb=false;
                int closeMode=s_vecStroke.closeMode;   // (#2895) 线框终化形态
                double durS=ImGui::GetTime()-s_vecStroke.startT;
                s_vecStroke.closeMode=0;
                s_paint.gpuLayers.clear();
                // (#2896风主令) 收尾: 通用控制点合并(密集采样→稀疏贝塞尔锚点,
                // 所有画笔共用) + 闭合终化/向下合并; 样式沿用起笔定liveSt
                // (#2862) 绑定线框勾选时: 左键新画的矢量笔画默认绑定当前画笔
                // (右键=背景色笔画不自动绑定, #14332风主令)
                editorFinishVectorStroke(sl,pts,pressures,ctx.brush.bindFrame&&!useBg,
                                         useBg,closeMode,durS);
                editorBrushHistArm();   // (#2862) 历史画笔20秒规则装载快照
            }
            break;
        }
        bool eraser=ctrl;
        // 画笔/橡皮参数分离: Ctrl擦除用eraser参数, 正常画用brush参数
        float paintOpacity = eraser ? ctx.eraser.opacity : ctx.brush.opacity;
        float radius = (eraser ? ctx.eraser.size : ctx.brush.size) * 0.5f;
        float hardness = eraser ? ctx.eraser.hardness : ctx.brush.hardness;
        int brushShape = (int)(eraser ? ctx.eraser.shape : ctx.brush.shape);
        // 压感笔: 压力调制大小+透明度(#14524硬度线性插值; 触摸/鼠标=满压
        // 不受影响; 喷枪完全不受压感)
        // (#2878统一链) 调制值供擦除直画链/gpuPaintEnd回读bbox; 统一链
        // (非擦除)压感承载于组压力(渲染端调制=与矢量模式同式)
        {
            float press = editorPenPressure();
            if (brushShape != 2) {
                float h = std::clamp(hardness, 0.f, 1.f);
                radius *= std::max(0.05f, std::pow(press, 0.75f * (1.f - h)));
                paintOpacity *= std::max(0.02f, std::pow(press, h));
            }
        }
        // (#14072-9) 右键=背景色笔迹(透明度=背景色alpha通道); 左键=前景色
        // (透明度=画笔透明度, 与前景色alpha经#14072-8双向同步)
        const uint8_t* strokeColor = eraser ? nullptr
                                : (s_rmbPaint ? ctx.gradient.c2 : ctx.brush.color);
        if (!eraser && s_rmbPaint)
            paintOpacity = ctx.gradient.c2[3] / 255.f;
        // (#14080) 画笔(非擦除)=新图层绘制+画完合并: dab实时画在透明承载层
        // (画布恒等精确对齐, 透明度有效), 释放时合并回各目标层; 擦除保持直画
        // (减alpha语义)。(#2750-4) 无选中像素层回退蒙版层; 范围限制同旧语义
        if(lDown&&inCanvas){
            if(!s_paint.painting){
                s_paint.painting=true; s_paint.lx=cx; s_paint.ly=cy;
                s_paint.origTargets=ctx.collectBrushTargets();
                for(Layer*tl:s_paint.origTargets)bakeAdjustForEdit(tl);   // 调色层先烘焙 (需求#2734-6)
                // 蒙版层编辑模式: 范围限制仅线框图层(目标蒙版自身不参与限制)
                bool maskMode=!s_paint.origTargets.empty()&&s_paint.origTargets[0]->isMaskLayer;
                s_paint.clipTex=getRangeClipTexture(ctx, maskMode);   // (#2740) GPU范围蒙版
                s_paint.group=++s_strokeGroupCtr;
                s_paint.gpuActive=!s_paint.origTargets.empty();   // 无目标=空笔画(不做任何事)
                s_paint.gpuErase=eraser; s_paint.gpuLX=cx; s_paint.gpuLY=cy;
                s_remDist = 0.f;
                s_accumDabs = 0.f;
                strokeBoundsBegin();
                uint8_t ec[4]={0,0,0,0};
                if(s_paint.gpuActive&&!eraser){
                    // (#2878/#14591统一链) 像素模式承载层=**矢量实时渲染**(与矢量
                    // 模式同一渲染链: 组序列+editorRenderLiveGrp直渲vectorTex;
                    // 像素链区别=clipTex/通道掩码生效+收尾烧录像素层), 位置=目标
                    // 层上方, 释放合并
                    s_paint.preCarrierActive=ctx.activeLayerIdx;
                    s_paint.preCarrierSel=ctx.multiSelectIndices;
                    s_paint.strokeLayer=editorBeginVectorStrokeLayer(
                        std::clamp(ctx.activeLayerIdx+1,0,(int)ctx.layers.size()),
                        "pxStroke");
                    s_paint.gpuLayers=s_paint.strokeLayer?std::vector<Layer*>{s_paint.strokeLayer}
                                                          :s_paint.origTargets;
                }else{
                    s_paint.strokeLayer=nullptr;
                    s_paint.gpuLayers=s_paint.origTargets;   // 擦除/无新层兜底直画
                }
                s_paint.gpuLayer=s_paint.gpuActive?s_paint.gpuLayers[0]:nullptr;
                if(s_paint.strokeLayer&&!eraser){
                    // (#14591) 组序列初始化+实时渲染样式(起笔定; 与矢量模式同款,
                    // clip/cmask=像素链语义)+首组渲染(起笔即矢量渲染)
                    // (#2878) 右键=背景色笔迹: 色与透明度均取背景色(含alpha,
                    // 与矢量模式liveSt同式 — 旧漏同步opacity=两模式右键浓度
                    // 不同根因)
                    s_paint.pxGrps.clear();
                    s_paint.pxLiveSt=vectorStyleFromBrush(ctx);
                    if(strokeColor){
                        memcpy(s_paint.pxLiveSt.color,strokeColor,4);
                        if(s_rmbPaint)
                            s_paint.pxLiveSt.opacity=ctx.gradient.c2[3]/255.f;
                    }
                    s_paint.idleT=0.f;
                    vecStrokeAddGrp(s_paint.pxGrps,cx,cy,editorPenPressure());
                    editorRenderLiveGrp(s_paint.strokeLayer,s_paint.pxGrps,
                                        s_paint.pxLiveSt,s_paint.clipTex,
                                        ctx.channelMask());
                }else{
                    gpuPaintSegmentMulti(s_paint.gpuLayers, cx, cy, cx, cy, radius, hardness, paintOpacity,
                                         eraser?ec:strokeColor, eraser, 1.f, brushShape, s_paint.clipTex);
                }
                strokeBoundsAdd(cx, cy, radius);
            } else if(s_paint.gpuActive) {
                uint8_t ec[4]={0,0,0,0};
                if(s_paint.strokeLayer&&!eraser){
                    // (#2878/#14591统一链) 续段=矢量模式同款流程: ≥2px采样组
                    // 追加+editorRenderLiveGrp全量重渲承载层vectorTex(与矢量
                    // 模式editorRenderLiveStroke同一条渲染链, 间距/透明度/
                    // 喷枪语义逐位一致)
                    bool addedGrp=false;
                    float thr=2.0f/g_viewer.scale; thr*=thr;
                    const VecGrp& lastG=s_paint.pxGrps.back();
                    float dx=cx-lastG.x,dy=cy-lastG.y;
                    if(dx*dx+dy*dy>=thr){
                        vecStrokeAddGrp(s_paint.pxGrps,cx,cy,editorPenPressure());
                        addedGrp=true;
                    }
                    // (#14519/#2878) 喷枪静止累积(矢量模式同款): 1/30s同位置
                    // 组压力累加(渲染时展开为N枚单位dab ADD, 浓度∝停留时间)
                    if(brushShape==2){
                        if(addedGrp)s_paint.idleT=0.f;
                        else{
                            s_paint.idleT+=ImGui::GetIO().DeltaTime;
                            const float kIdle=1.f/30.f;
                            float mx2,my2;
                            screenToCanvas(ImGui::GetIO().MousePos.x,
                                           ImGui::GetIO().MousePos.y,mx2,my2);
                            int nIdle=0;
                            while(s_paint.idleT>=kIdle&&nIdle<10){
                                s_paint.idleT-=kIdle;
                                nIdle++;
                                vecStrokeAddGrp(s_paint.pxGrps,mx2,my2,editorPenPressure());
                                strokeBoundsAdd(mx2,my2,radius);
                            }
                            addedGrp=addedGrp||nIdle>0;
                        }
                    }
                    if(addedGrp){
                        editorRenderLiveGrp(s_paint.strokeLayer,s_paint.pxGrps,
                                            s_paint.pxLiveSt,s_paint.clipTex,
                                            ctx.channelMask());
                        if(s_strokeBoundsValid)   // 脏区上屏(笔画bbox)
                            ctx.markSceneDirtyCanvasRect((int)std::floor(s_strokeMinX),
                                                         (int)std::floor(s_strokeMinY),
                                                         (int)std::ceil(s_strokeMaxX),
                                                         (int)std::ceil(s_strokeMaxY));
                    }
                }else{
                    gpuPaintSegmentMulti(s_paint.gpuLayers, s_paint.gpuLX, s_paint.gpuLY, cx, cy, radius,
                                         hardness, paintOpacity,
                                         eraser?ec:strokeColor, eraser, 1.f, brushShape, s_paint.clipTex);
                }
                strokeBoundsAdd(s_paint.gpuLX, s_paint.gpuLY, radius);
                strokeBoundsAdd(cx, cy, radius);
                s_paint.gpuLX=cx; s_paint.gpuLY=cy;
                s_paint.lx=cx; s_paint.ly=cy;
            }
        }
        if(lRel&&s_paint.painting){
            s_paint.painting=false;
            if(!eraser)editorBrushHistArm();   // (#2862) 历史画笔20秒规则装载快照(实际绘画, 橡皮不入)
            if(s_paint.gpuActive){
                if(s_paint.strokeLayer){
                    // (#2878统一链) 释放=精确尾锚点(矢量模式同款#14578)+最终
                    // 渲染→editorFinishPixelStroke烧录(vectorTex全量内容=
                    // 绘画中内容, 零重算零替换)
                    float ex2,ey2;screenToCanvas(ImGui::GetIO().MousePos.x,
                                                 ImGui::GetIO().MousePos.y,ex2,ey2);
                    const VecGrp& lastG=s_paint.pxGrps.back();
                    float rdx=ex2-lastG.x, rdy=ey2-lastG.y;
                    if(rdx*rdx+rdy*rdy>1e-6f){
                        vecStrokeAddGrp(s_paint.pxGrps,ex2,ey2,editorPenPressure());
                        strokeBoundsAdd(ex2,ey2,radius);
                    }
                    editorRenderLiveGrp(s_paint.strokeLayer,s_paint.pxGrps,
                                        s_paint.pxLiveSt,s_paint.clipTex,
                                        ctx.channelMask());
                    if(s_strokeBoundsValid)
                        ctx.markSceneDirtyCanvasRect((int)std::floor(s_strokeMinX),
                                                     (int)std::floor(s_strokeMinY),
                                                     (int)std::ceil(s_strokeMaxX),
                                                     (int)std::ceil(s_strokeMaxY));
                    editorFinishPixelStroke();
                }else{
                    for(Layer* tl : s_paint.gpuLayers) gpuPaintEnd(tl, s_paint.gpuErase, s_paint.group);
                }
            }
            s_paint.gpuActive=false; s_paint.gpuLayer=nullptr; s_paint.gpuLayers.clear();
            ctx.markDirty();
            // (#2678) pushHistorySnapshot延迟到异步回读完成帧
            // (editorPollPendingStrokes内) — 释放瞬间零冻结
        }
        break;}
    case Tool::Eraser:{
        float radius=ctx.eraser.size*0.5f;
        float paintOpacity=ctx.eraser.opacity;
        float hardness=ctx.eraser.hardness;
        int brushShape=(int)ctx.eraser.shape;
        // 压感笔: 压力调制大小+透明度(#14524硬度线性插值; 喷枪形状不受压感)
        {
            float press = editorPenPressure();
            if (brushShape != 2) {
                float h = std::clamp(hardness, 0.f, 1.f);
                radius *= std::max(0.05f, std::pow(press, 0.75f * (1.f - h)));
                paintOpacity *= std::max(0.02f, std::pow(press, h));
            }
        }
        // (#14072-5) Shift+左键=矢量渐变填充(固定功能): 不起新擦除
        if(!s_paint.painting&&ImGui::GetIO().KeyShift)
            break;
        // 多图层直接擦除(需求#2734-5): 直接作用于选中且未锁定的所有像素图层
        // (#2750-4) 无选中未锁定像素图层时回退到蒙版图层(橡皮减其alpha=减强度);
        // 蒙版为编辑目标时范围限制仅来自选中线框图层
        if(lDown&&inCanvas){
            if(!s_paint.painting){
                s_paint.painting=true; s_paint.lx=cx; s_paint.ly=cy;
                s_paint.gpuLayers=ctx.collectBrushTargets();
                for(Layer*tl:s_paint.gpuLayers)bakeAdjustForEdit(tl);   // 调色层先烘焙 (需求#2734-6)
                bool maskMode=!s_paint.gpuLayers.empty()&&s_paint.gpuLayers[0]->isMaskLayer;
                s_paint.clipTex=getRangeClipTexture(ctx, maskMode);   // (#2740) GPU范围蒙版
                s_paint.group=++s_strokeGroupCtr;
                s_paint.gpuActive=!s_paint.gpuLayers.empty();
                s_paint.gpuLayer=s_paint.gpuActive?s_paint.gpuLayers[0]:nullptr;
                s_paint.gpuErase=true; s_paint.gpuLX=cx; s_paint.gpuLY=cy;
                s_remDist = 0.f;
                s_accumDabs = 0.f;
                strokeBoundsBegin();
                uint8_t ec[4]={0,0,0,0};
                gpuPaintSegmentMulti(s_paint.gpuLayers, cx, cy, cx, cy, radius, hardness,
                                     paintOpacity, ec, true, 1.f, brushShape, s_paint.clipTex);
                strokeBoundsAdd(cx, cy, radius);
            } else if(s_paint.gpuActive) {
                uint8_t ec[4]={0,0,0,0};
                gpuPaintSegmentMulti(s_paint.gpuLayers, s_paint.gpuLX, s_paint.gpuLY, cx, cy,
                                     radius, hardness, paintOpacity, ec, true, 1.f,
                                     brushShape, s_paint.clipTex);
                strokeBoundsAdd(s_paint.gpuLX, s_paint.gpuLY, radius);
                strokeBoundsAdd(cx, cy, radius);
                s_paint.gpuLX=cx; s_paint.gpuLY=cy;
                s_paint.lx=cx; s_paint.ly=cy;
            }
        }
        if(lRel&&s_paint.painting){
            s_paint.painting=false;
            if(s_paint.gpuActive){
                for(Layer* tl : s_paint.gpuLayers) gpuPaintEnd(tl, true, s_paint.group);
            }
            s_paint.gpuActive=false; s_paint.gpuLayer=nullptr; s_paint.gpuLayers.clear();
            ctx.markDirty();
            // (#2678) pushHistorySnapshot延迟到异步回读完成帧
        }
        break;}
    case Tool::Fill:
        // 多图层直接填充(需求#2734-4): 选中且未锁定的所有像素图层, 范围∩选区限制
        if(lClick&&inCanvas){
            auto targets=ctx.collectPaintTargets();
            if(!targets.empty()){
                for(Layer*tl:targets)bakeAdjustForEdit(tl);   // 调色层先烘焙 (需求#2734-6)
                Selection clipSel=buildClipSelection(ctx);   // (#2740) GPU范围蒙版
                for(Layer*el:targets){
                    // 种子点: 画布→图层本地空间(变换图层正确)
                    float fx,fy;canvasToLayerLocal(el,(float)ix,(float)iy,fx,fy);
                    floodFill(el,(int)fx,(int)fy,ctx.brush.color,ctx.fillParams.tolerance,ctx.fillParams.contiguous,&clipSel,ctx.channelMask());
                    el->texDirty=true;
                }
                ctx.markDirty();pushHistorySnapshot();
            }
        }
        break;
    case Tool::Gradient:
        if(lClick&&inCanvas){
            s_grad.drag=true;s_grad.sx=cx;s_grad.sy=cy;
            // (#14073-1) 渐变填充工具对选中的矢量图线框图层的线框有效
            // (等同线框工具Shift+左键矢量渐变): 激活矢量渐变拖拽(选中层含矢量线框时)
            // Shift+左键路径由input_handler统一激活并toast, 此处仅普通左键
            // (#2858) press期望屏幕坐标(内部screenToCanvas), 原传画布坐标cx,cy
            // 致双重变换: 起点被压到视口相关窄带且dy按缩放比压缩 → 渐变轴趋平
            if(!ImGui::GetIO().KeyShift)editorVectorGradientPress(mx,my);
        }
        if(lRel&&s_grad.drag){
            s_grad.drag=false;
            float ex2,ey2;screenToCanvas(ImGui::GetIO().MousePos.x,ImGui::GetIO().MousePos.y,ex2,ey2);
            // (#14073-1) 释放时应用矢量渐变填充(命中选中矢量线框)
            editorVectorGradientRelease();
            // 多图层直接渐变(需求#2734-4): 选中且未锁定的所有像素图层, 范围∩选区限制
            auto targets=ctx.collectPaintTargets();
            if(!targets.empty()){
                for(Layer*tl:targets)bakeAdjustForEdit(tl);   // 调色层先烘焙 (需求#2734-6)
                uint64_t grp=++s_strokeGroupCtr;   // N层一笔=一次undo
                render::TexHandle clip=getRangeClipTexture(ctx);   // (#2740) GPU范围蒙版
                // (#2678) GPU渐变优先: 单quad per-pixel着色零CPU循环;
                // 像素/undo走异步回读(完成帧快照)
                for(Layer*el:targets){
                    // 渐变端点: 画布→图层本地空间(变换图层正确)
                    float gsx,gsy,gex,gey;
                    canvasToLayerLocal(el,s_grad.sx,s_grad.sy,gsx,gsy);
                    canvasToLayerLocal(el,ex2,ey2,gex,gey);
                    if(!gpuGradient(el,gsx,gsy,gex,gey,ctx.brush.color,ctx.gradient.c2,ctx.gradient.type,clip,grp)){
                        Selection clipSel=buildClipSelection(ctx);
                        drawGradient(el,gsx,gsy,gex,gey,ctx.brush.color,ctx.gradient.c2,ctx.gradient.type,&clipSel,ctx.channelMask());
                        el->texDirty=true;
                    }
                }
                ctx.markDirty();
                // CPU回退路径无异步回读, 立即快照; GPU路径延迟到回读完成帧(组清空统一push)
                bool anyCpu=false;
                for(Layer*el:targets) if(el->texDirty){anyCpu=true;break;}
                if(anyCpu) pushHistorySnapshot();
            }
        }
        break;
    case Tool::Eyedropper:{
        // (#2847风主令) 矢量层取色走GPU: 完成帧非阻塞消费异步采样结果, 并按当前
        // 鼠标位置发起新请求(滞后1帧, 点击时缓存已就绪)
        vecPickPollDone();
        if(onImage&&inCanvas) vecPickRequest(ctx, ix, iy);
        bool rClickEd=ImGui::IsMouseClicked(ImGuiMouseButton_Right)&&onImage;
        // (#2963) 单像素合成采样提取为公用editorSamplePixelComposite(取色与
        // 像素放大镜共用); 放大镜渲染移至switch后统一处(全局化)
        if(lClick&&inCanvas){
            uint8_t rgba[4]; editorSamplePixelComposite(ctx,ix,iy,rgba);
            memcpy(ctx.brush.color,rgba,4); // 左键=前景色
            // (#14072-8) 前景色alpha→画笔透明度同步联动
            ctx.brush.opacity=ctx.brush.color[3]/255.f;
        }
        if(rClickEd&&inCanvas){
            uint8_t rgba[4]; editorSamplePixelComposite(ctx,ix,iy,rgba);
            memcpy(ctx.gradient.c2,rgba,4); // 右键=背景色
        }
        break;}
    case Tool::SelectRect:
        if(lClick&&!s_sel.sel){s_sel.sel=true;s_sel.sx=cx;s_sel.sy=cy;}
        if(lDown&&s_sel.sel){s_sel.cx=cx;s_sel.cy=cy;selectRect(ctx.selection,ctx.canvasW,ctx.canvasH,s_sel.sx,s_sel.sy,s_sel.cx,s_sel.cy,ctx.selectionFeather);}
        break;
    case Tool::SelectEllipse:
        if(lClick&&!s_sel.sel){s_sel.sel=true;s_sel.sx=cx;s_sel.sy=cy;}
        if(lDown&&s_sel.sel){s_sel.cx=cx;s_sel.cy=cy;float tcx=(s_sel.sx+s_sel.cx)*0.5f,tcy=(s_sel.sy+s_sel.cy)*0.5f,rx=std::abs(s_sel.cx-s_sel.sx)*0.5f,ry=std::abs(s_sel.cy-s_sel.sy)*0.5f;selectEllipse(ctx.selection,ctx.canvasW,ctx.canvasH,tcx,tcy,rx,ry,ctx.selectionFeather);}
        break;
    case Tool::SelectLasso:
        if(lClick&&!s_sel.sel){s_sel.sel=true;s_sel.lasso.clear();s_sel.lasso.push_back(cx);s_sel.lasso.push_back(cy);}
        if(lDown&&s_sel.sel){float lx3=s_sel.lasso[s_sel.lasso.size()-2],ly3=s_sel.lasso[s_sel.lasso.size()-1];if((cx-lx3)*(cx-lx3)+(cy-ly3)*(cy-ly3)>16){s_sel.lasso.push_back(cx);s_sel.lasso.push_back(cy);}}
        break;
    case Tool::SelectMagic:
        if(lClick&&inCanvas){
            // 魔术棒在所有可见图层合成的像素上操作(而非单个图层)
            // 修复: 之前使用activeLayer, 当活动层为空透明层时无法选中任何区域
            selectMagicWandComposite(ctx.selection,ctx.layers,ctx.canvasW,ctx.canvasH,ix,iy,
                ctx.magicWand.tolerance, true, ctx.magicWand.feather);
            // 从选区自动生成贝塞尔曲线
            if(ctx.selection.hasSelection()){
                auto contourList=magicWandToAnchors(ctx.selection,ctx.canvasW,ctx.canvasH,ctx.magicWand.precision);
                for(auto&anchors:contourList){
                    if(anchors.size()<3)continue;
                    // 添加到overlay曲线系统 (pair<float,float> → ImVec2)
                    BezierCurve bc;
                    bc.anchors.reserve(anchors.size());
                    for(const auto&[px,py]:anchors)
                        bc.anchors.push_back(ImVec2(px,py));
                    g_overlay.currentCurves().push_back(std::move(bc));
                }
                if(!contourList.empty()){
                    g_overlay.resetInteraction();
                    s_curveMaskDirty=true;
                    // 不调用pushHistorySnapshot — 由curve-layer sync在检测到新曲线时
                    // 统一创建图层并push，确保undo能一步回到魔术棒前状态
                }
            }
        }
        break;
    case Tool::Text: {
        // (#2947/#2952) 文本图层交互: 点击文本框→聚焦并把光标定位到鼠标处文字
        // 之后(R2); 空白点击→新建文本框(必要时新建文本层); Alt 拖动整体移动,
        // 拖边缩放宽/高, 拖角等比缩放(含字号; 右上角让位红叉删除按钮 R6);
        // 键入直通改 TextItem.text 并重烘焙(R8 历史=文字+参数增量栈);
        // Esc=未修改新项删除 / 已有项切回平移工具(R7)。
        struct TxDrag{int mode=0;int layer=-1,item=-1,edges=0;
                      float sx=0,sy=0,bx=0,by=0,bw=0,bh=0,bfs=0;bool moved=false;
                      fccedit::TextItem base;};   // (#2952 R8) 拖动前项态(增量入栈基准)
        static TxDrag s_txd;
        const float tolC=std::max(2.f,8.f/std::max(0.05f,g_viewer.scale));

        // ── (#2951) 键入直通(拖拽进行中不响应, 与鼠标操作互斥; 含 R7 Esc) ──
        if(!s_txd.mode) editorTextInputTick(ctx);

        // ── (#2952 R6) 焦点项右上角红叉命中(优先于句柄拖拽/体内聚焦) → 删除该项 ──
        bool xHit=false;
        if(lClick&&inCanvas){
            int fl=ctx.textParams.focusLayer, fi=ctx.textParams.focusItem;
            if(fl>=0&&fi>=0&&fl<(int)ctx.layers.size()){
                Layer* fL=ctx.layers[fl].get();
                if(fL&&fL->isTextLayer&&!fL->locked&&fi<(int)fL->textItems.size()&&
                   (!ctx.pageMode()||fL->page==ctx.currentEditPage())){
                    float x,y,w,h;textItemRectPx(ctx,fL->textItems[fi],x,y,w,h);
                    float sx_=0,sy_=0;ctx.canvasToScreen(x+w,y,sx_,sy_);
                    const float bx=sx_+uiPx(10.f),by=sy_-uiPx(10.f),br=uiPx(9.f);   // 与绘制口径一致(#15195 uiPx化)
                    if(std::abs(mx-bx)<=br&&std::abs(my-by)<=br){
                        TextOpRec op; op.layerHistId=fL->histId; op.item=fi;
                        op.isDelete=true; op.newState=fL->textItems[fi];
                        fL->textItems.erase(fL->textItems.begin()+fi);
                        ctx.textParams.focusLayer=-1; ctx.textParams.focusItem=-1;
                        s_txc.layer=s_txc.item=-1; s_txc.posValid=false; s_txOpOpen=false;
                        rebakeTextLayer(fL);
                        pushTextHistory(op);      // (#2952 R8) 删除=增量步(无像素快照)
                        ctx.markDirty(); g_viewer.needsUpdate=true;
                        xHit=true;
                    }
                }
            }
        }

        // ── (#2952 D5) 按下只记录候选: 位移>4px→拖动(项移动/缩放|空白平移画布),
        // 原地释放→点击(焦点+光标定位|空白新建)。拖动文本框=移动, 拖空白=平移
        // (不再"按下即新建/按下即focus"误触; 平移收尾不入历史) ──
        struct TxPress{bool active=false;float sx=0,sy=0,mSx=0,mSy=0;
                       int layer=-1,item=-1,edges=0;};
        static TxPress s_txp;
        // (#2952 D5) 空白平移基准(Hand 绝对delta语义, 独立状态不与笔迹 s_paint 纠缠)
        static bool s_txPan=false;
        static float s_txPanLx=0,s_txPanLy=0,s_txPanOffX=0,s_txPanOffY=0;
        if(lClick&&!xHit&&inCanvas){
            int hl=-1,hi=-1;
            const bool onText=textHitAny(ctx,cx,cy,tolC,hl,hi);
            s_txp.active=true;
            s_txp.sx=cx;s_txp.sy=cy;s_txp.mSx=mx;s_txp.mSy=my;
            s_txp.layer=onText?hl:-1;s_txp.item=onText?hi:-1;s_txp.edges=0;
            if(onText){
                Layer* tl=ctx.layers[hl].get();
                if(tl&&hi<(int)tl->textItems.size())
                    s_txp.edges=textItemHitTest(ctx,tl->textItems[hi],cx,cy,tolC).edges;
            }
            dbgPrint("[D5diag] CAND c=(%.1f,%.1f) m=(%.1f,%.1f) onText=%d\n",
                     cx,cy,mx,my,onText);   // (#2952 D5diag) 候选建立帧
        }
        // 候选期位移>4px → 确定拖动会话(项: Alt/角/边/体内=1移动; 空白: 平移)
        if(s_txp.active&&lDown&&!s_txd.mode){
            // (#2952 D5) 候选期持续出帧: 静止帧泵(#2678)无焦点光标时休眠,
            // 拖动 move 消息积压到释放帧同帧合并(lClick→lRel 跳过拖动判定)。
            // 真实物理拖动消息密集帧率高不受影响; 注入/低速拖动须逐帧消费。
            g_viewer.needsUpdate=true;
            const float ddx=mx-s_txp.mSx,ddy=my-s_txp.mSy;
            if(std::abs(ddx)>4.f||std::abs(ddy)>4.f){
                dbgPrint("[D5diag] DRAG ddx=%.1f ddy=%.1f lay=%d itm=%d edges=%d\n",
                         ddx,ddy,s_txp.layer,s_txp.item,s_txp.edges);   // (#2952 D5diag)
                bool began=false;
                if(s_txp.layer>=0&&s_txp.layer<(int)ctx.layers.size()){
                    Layer* tl=ctx.layers[s_txp.layer].get();
                    if(tl&&tl->isTextLayer&&!tl->locked&&
                       s_txp.item<(int)tl->textItems.size()){
                        fccedit::TextItem& t=tl->textItems[s_txp.item];
                        const bool corner=(s_txp.edges&3)&&(s_txp.edges&12);
                        const bool topRight=(s_txp.edges&2)&&(s_txp.edges&4);   // (#2952 R6) 红叉区让位
                        if(ImGui::GetIO().KeyAlt)s_txd.mode=1;
                        else if(corner&&!topRight)s_txd.mode=3;
                        else if(s_txp.edges&&!topRight)s_txd.mode=2;
                        else s_txd.mode=1;   // 体内拖动=移动文本框(D5)
                        s_txd.layer=s_txp.layer;s_txd.item=s_txp.item;s_txd.edges=s_txp.edges;
                        s_txd.sx=cx;s_txd.sy=cy;s_txd.bx=t.x;s_txd.by=t.y;
                        s_txd.bw=t.w;s_txd.bh=t.h;s_txd.bfs=t.fontSizePx;s_txd.moved=true;
                        s_txd.base=t;   // (#2952 R8) 变换前项态
                        // 拖动会话建立焦点(参数面板同步+光标可见)
                        textParamsFromItem(ctx,t);
                        ctx.textParams.focusLayer=s_txp.layer;ctx.textParams.focusItem=s_txp.item;
                        s_txc.layer=s_txp.layer;s_txc.item=s_txp.item;
                        s_txc.bytePos=(int)t.text.size();
                        s_txOpBase=t;s_txOpOpen=false;
                        began=true;
                    }
                } else if(inCanvas){
                    // 空白拖动=平移画布(不新建; 绝对delta防丢帧跳变)
                    s_txPan=true;s_txPanLx=mx;s_txPanLy=my;
                    s_txPanOffX=g_viewer.offsetX;s_txPanOffY=g_viewer.offsetY;
                    began=true;
                }
                if(began)s_txp.active=false;   // 进入拖动/平移会话
            }
        }
        // 空白平移逐帧跟随(收尾无历史记录)
        if(s_txPan&&lDown){
            g_viewer.needsUpdate=true;   // (#2952 D5) 平移期持续出帧(跟手)
            g_viewer.offsetX=s_txPanOffX+(mx-s_txPanLx);
            g_viewer.offsetY=s_txPanOffY+(my-s_txPanLy);
            g_viewer.targetOffsetX=g_viewer.offsetX;g_viewer.targetOffsetY=g_viewer.offsetY;
        }
        if(!lDown&&s_txPan)s_txPan=false;

        // ── (#2952 D5) 原地释放=点击: 命中项→焦点+光标定位; 空白→新建 ──
        if(lRel&&s_txp.active){
            dbgPrint("[D5diag] REL点击 c=(%.1f,%.1f) lay=%d itm=%d\n",
                     cx,cy,s_txp.layer,s_txp.item);   // (#2952 D5diag)
            s_txp.active=false;
            if(!xHit&&inCanvas){
                int hl=s_txp.layer,hi=s_txp.item;
                if(hl>=0&&hl<(int)ctx.layers.size()){
                    Layer* tl=ctx.layers[hl].get();
                    if(tl&&tl->isTextLayer&&hi<(int)tl->textItems.size()){
                        fccedit::TextItem& t=tl->textItems[hi];
                        textParamsFromItem(ctx,t);
                        ctx.textParams.focusLayer=hl; ctx.textParams.focusItem=hi;
                        // (#2952 R2 风主断言) 光标落在鼠标处文字后面(非文本末尾):
                        // 锚定 caret 会话到新焦点项, 防 tick"焦点切换重置到末尾"覆盖
                        s_txc.layer=hl; s_txc.item=hi; s_txOpBase=t; s_txOpOpen=false;
                        txCaretFromClick(ctx,t,cx,cy);
                        // (#2951 风主断言) 命中已有文本框: 图层选中集/活动层不动
                        // (编辑目标=textParams.focus, 与图层选择解耦)
                        // (#2952 D1) 聚焦预取: 该项被编辑后的背景 PNG 后台预渲染
                        // (首个键击 #bgrm 命中缓存→收割即时, 瞬态双叠窗口≈0)
                        std::vector<int> pf;
                        for(const auto& r:t.srcRuns)
                            if(r.objIndex>=0)pf.push_back(r.objIndex);
                        if(!pf.empty())
                            editor::editorTextBgPrefetch(
                                tl->page>=0?tl->page:ctx.pdfEditPage,pf);
                        g_viewer.needsUpdate=true;
                    }
                } else if(inCanvas){
                    // 空白点击: 已选中文本层→鼠标处新建文本框; 否则新建文本图层并选中
                    Layer* tl=nullptr;int tli=-1;
                    for(int idx:ctx.getSelectedIndices()){
                        if(idx<0||idx>=(int)ctx.layers.size())continue;
                        Layer* sl=ctx.layers[idx].get();
                        if(sl&&sl->isTextLayer&&!sl->locked){tl=sl;tli=idx;break;}
                    }
                    bool newLayer=false; std::string layerName; int layerPage=-1;
                    if(!tl){
                        tl=newTextLayer(ctx);
                        if(!tl)goto txClickDone;
                        // 按指针定位新层真实索引(addLayerAt 页组内插入语义 + renumber
                        // 交互下 size()-1/active 均不可靠, #2950实测focus错位根因)
                        tli=-1;
                        for(int k=0;k<(int)ctx.layers.size();k++)
                            if(ctx.layers[k].get()==tl){tli=k;break;}
                        if(tli<0)goto txClickDone;
                        ctx.multiSelectIndices.clear();
                        newLayer=true;
                        layerName=layerNameStripPage(tl->name);
                        layerPage=tl->page;
                    }
                    {
                        int ii=newTextItem(ctx,tl,cx,cy);
                        rebakeTextLayer(tl);
                        ctx.textParams.focusLayer=tli;ctx.textParams.focusItem=ii;
                        s_txc.layer=tli;s_txc.item=ii;
                        s_txc.bytePos=(int)tl->textItems[ii].text.size();
                        s_txOpBase=tl->textItems[ii]; s_txOpOpen=false;
                        // (#2952 R8) 结构步入栈(新建文本层+首项 / 已有层新增项),
                        // 取代旧 pushHistorySnapshot 全层像素快照
                        TextOpRec op; op.layerHistId=tl->histId; op.item=ii;
                        op.newState=tl->textItems[ii];
                        if(newLayer){ op.newLayer=true; op.layerName=layerName; op.layerPage=layerPage; }
                        else op.isNew=true;
                        pushTextHistory(op);
                        ctx.markDirty();g_viewer.needsUpdate=true;
                    }
                    txClickDone:;
                }
            }
        }

        // ── 拖动: Alt 整体移动 / 边缩放 / 角等比缩放(含字号) ──
        if(s_txd.mode&&lDown&&s_txd.layer>=0&&s_txd.layer<(int)ctx.layers.size()){
            Layer* tl=ctx.layers[s_txd.layer].get();
            if(tl&&tl->isTextLayer&&s_txd.item<(int)tl->textItems.size()){
                fccedit::TextItem& t=tl->textItems[s_txd.item];
                float dx=cx-s_txd.sx,dy=cy-s_txd.sy;
                float cwF=(float)ctx.canvasW,chF=(float)ctx.canvasH;
                if(s_txd.mode==1){ t.x=s_txd.bx+dx/cwF; t.y=s_txd.by+dy/chF; }
                else{
                    // (#16191) 角/边拖动=改框大小(w/h), 不缩放字号
                    float nx=s_txd.bx,ny=s_txd.by,nw=s_txd.bw,nh=s_txd.bh;
                    const float minPx=8.f;
                    if(s_txd.edges&1){ nx=s_txd.bx+dx/cwF; nw=s_txd.bw-dx/cwF; }
                    if(s_txd.edges&2){ nw=s_txd.bw+dx/cwF; }
                    if(s_txd.edges&4){ ny=s_txd.by+dy/chF; nh=s_txd.bh-dy/chF; }
                    if(s_txd.edges&8){ nh=s_txd.bh+dy/chF; }
                    if(nw*cwF<minPx){ if(s_txd.edges&1)nx=s_txd.bx+s_txd.bw-minPx/cwF; nw=minPx/cwF; }
                    if(nh*chF<minPx){ if(s_txd.edges&4)ny=s_txd.by+s_txd.bh-minPx/cwF; nh=minPx/cwF; }
                    t.x=nx;t.y=ny;t.w=nw;t.h=nh;
                }
                if(dx||dy)s_txd.moved=true;
                fccedit::layoutTextItem(t,ctx.canvasW,ctx.canvasH);
                rebakeTextLayer(tl);
                ctx.markDirty();g_viewer.needsUpdate=true;
            }
        }
        if(lRel&&s_txd.mode){
            // (#2952 R8) 变换收尾=参数增量步(一次拖动一步 undo, 无像素快照)
            if(s_txd.moved&&s_txd.layer>=0&&s_txd.layer<(int)ctx.layers.size()){
                Layer* tl=ctx.layers[s_txd.layer].get();
                if(tl&&tl->isTextLayer&&s_txd.item<(int)tl->textItems.size())
                    txPushEditOp(s_txd.layer,s_txd.item,s_txd.base,tl->textItems[s_txd.item]);
            }
            s_txd.mode=0;
        }

        // ── (#15195风主令) 文本框边框+操作指示重做(文本工具激活; 只显示当前
        // 归宿页)。三重操作指示, 尺寸全部 uiPx(DPI/字号自适应):
        // ① 边框: 非聚焦=灰框(悬停提亮=可点击编辑); 聚焦=高亮蓝粗框+外发光;
        // ② 句柄形状语义: 角=等比缩放(含字号)方块, 边中=单向缩放短杠(杠方向=
        //    缩放轴), 右上角让位红叉删除按钮; 句柄悬停高亮;
        // ③ 光标: 悬停/拖动按操作域切换(ResizeEW/NS/NESW/NWSE/ResizeAll/
        //    TextInput) — 拖动语义与 D5 按下判定(edges/Alt/体内)逐一同构。 ──
        int hovL=-1,hovI=-1,hovE=0;
        if(!s_txd.mode&&inCanvas){
            if(textHitAny(ctx,cx,cy,tolC,hovL,hovI)){
                Layer* hovLl=ctx.layers[hovL].get();
                if(hovLl&&hovI>=0&&hovI<(int)hovLl->textItems.size())
                    hovE=textItemHitTest(ctx,hovLl->textItems[hovI],cx,cy,tolC).edges;
            }
        }
        // ③ 光标指示(每帧: 拖动会话 > 悬停项)
        if(s_txd.mode==1)
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);      // 移动会话(体内/Alt)
        else if(s_txd.mode){
            const int e=s_txd.edges;
            if((e&3)&&(e&12)){
                const bool tlBr=(e&1&&e&4)||(e&2&&e&8);             // 左上↔右下角
                ImGui::SetMouseCursor(tlBr?ImGuiMouseCursor_ResizeNWSE
                                         :ImGuiMouseCursor_ResizeNESW);
            } else if(e&3) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            else           ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        } else if(hovL>=0){
            if(ImGui::GetIO().KeyAlt)
                ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);  // Alt 悬停=整体移动
            else if(hovE){
                if((hovE&3)&&(hovE&12)){
                    const bool tlBr=(hovE&1&&hovE&4)||(hovE&2&&hovE&8);
                    ImGui::SetMouseCursor(tlBr?ImGuiMouseCursor_ResizeNWSE
                                             :ImGuiMouseCursor_ResizeNESW);
                } else if(hovE&3) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
                else              ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
            } else ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput); // 框体=点击编辑
        }
        // ①② 边框+句柄绘制
        for(int li=0;li<(int)ctx.layers.size();li++){
            Layer* l=ctx.layers[li].get();
            if(!l||!l->isTextLayer)continue;
            if(ctx.pageMode()&&l->page!=ctx.currentEditPage())continue;
            for(int ii=0;ii<(int)l->textItems.size();ii++){
                float x,y,w,h;textItemRectPx(ctx,l->textItems[ii],x,y,w,h);
                ImVec2 c4[4];float sx_,sy_;
                ctx.canvasToScreen(x,y,sx_,sy_);         c4[0]={sx_,sy_};   // 左上(L|T=5)
                ctx.canvasToScreen(x+w,y,sx_,sy_);       c4[1]={sx_,sy_};   // 右上(R|T=6, 让位红叉)
                ctx.canvasToScreen(x+w,y+h,sx_,sy_);     c4[2]={sx_,sy_};   // 右下(R|B=10)
                ctx.canvasToScreen(x,y+h,sx_,sy_);       c4[3]={sx_,sy_};   // 左下(L|B=9)
                const bool focusItem=(li==ctx.textParams.focusLayer&&ii==ctx.textParams.focusItem);
                const bool hovItem=(li==hovL&&ii==hovI&&!focusItem);
                // (#16187) 边框/指示器反色渲染(白色+invertBlend回调, result=1-dst)
                dl->AddCallback(invertBlendOnCb,nullptr);
                const ImDrawListFlags prevF=dl->Flags;   // (#16191) 关AA=精确单像素硬边
                dl->Flags&=~(ImDrawListFlags_AntiAliasedLines|ImDrawListFlags_AntiAliasedLinesUseTex);
                if(focusItem){
                    dl->AddPolyline(c4,4,IM_COL32_WHITE,1.0f,ImDrawFlags_Closed); // 主框(单像素)
                } else {
                    dl->AddPolyline(c4,4,hovItem?IM_COL32_WHITE:IM_COL32(255,255,255,160),
                                    1.0f,ImDrawFlags_Closed);
                }
                dl->Flags=prevF;   // 恢复AA旗标(句柄填充不受影响)
                if(!focusItem&&!hovItem)continue;   // 句柄只画聚焦/悬停项
                // ② 角句柄(等比缩放): TL(c4[0])/BR(c4[2])/BL(c4[3]); TR(c4[1])让位红叉
                const float hs=uiPx(3.25f);   // (#16192) 方块大小减半
                // (#16195) 方块外移hs: 不与框线重叠(重叠区双重反色失效)
                const ImVec2 hpos[3]={c4[0]-ImVec2(hs,hs), c4[2]+ImVec2(hs,hs),
                                     ImVec2(c4[3].x-hs,c4[3].y+hs)};
                const ImVec2* cpos[3]={&hpos[0],&hpos[1],&hpos[2]};
                for(int k=0;k<3;k++){
                    // (#16195) 反色实心方块(无描边)
                    dl->AddRectFilled(*cpos[k]-ImVec2(hs,hs),*cpos[k]+ImVec2(hs,hs),
                                      IM_COL32_WHITE,uiPx(2.f));
                }
                dl->AddCallback(invertBlendOffCb,nullptr);   // (#16187) 红叉不反色
                if(focusItem){
                    // 红叉删除按钮(框外右上; 尺寸与 R6 命中口径共用 uiPx)
                    const float bx=c4[1].x+uiPx(10.f),by=c4[1].y-uiPx(10.f);
                    const float br=uiPx(9.f),xw=uiPx(4.5f);
                    dl->AddRectFilled({bx-br,by-br},{bx+br,by+br},IM_COL32(46,46,54,235),uiPx(3.f));
                    dl->AddLine({bx-xw,by-xw},{bx+xw,by+xw},IM_COL32(235,72,72,255),uiPx(2.f));
                    dl->AddLine({bx-xw,by+xw},{bx+xw,by-xw},IM_COL32(235,72,72,255),uiPx(2.f));
                }
            }
        }
        // ── (#2951) 焦点框光标(唯一新增绘制: 画布闪烁竖线, 无 imgui 窗口) ──
        editorTextDrawCaret(ctx, dl);
        break;
    }
    case Tool::Move:
        // 移动工具: 左键拖动移动选中图层, 滚轮缩放图层(在滚轮处理中)
        // 锁定图层禁止变换
        if(ctx.anySelectedLocked()) break;
        // lDown已包含dragTrack(按下在图片上后, 移出图片仍继续追踪), 不再额外检查onImage
        if(lDown){
            if(!s_paint.painting){s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;}
            else{
                float dx=cx-s_paint.lx,dy=cy-s_paint.ly;s_paint.lx=cx;s_paint.ly=cy;
                // 移动所有选中图层: curve图层移动锚点(归一化坐标), 普通图层移动offset
                auto selIndices=ctx.getSelectedIndices();
                bool anyCurve=false;
                for(int idx:selIndices){
                    if(idx<0||idx>=(int)ctx.layers.size())continue;
                    Layer* sl=ctx.layers[idx].get();
                    if(sl->isCurveLayer){
                        anyCurve=true;
                        float dxN=dx/ctx.canvasW, dyN=dy/ctx.canvasH;
                        for(auto&curvePts:sl->curveAnchors){
                            for(auto&pt:curvePts){pt.x+=dxN;pt.y+=dyN;}
                        }
                    } else {
                        sl->offsetX+=dx;sl->offsetY+=dy;
                    }
                }
                if(anyCurve){
                    // 拖拽时直接更新overlay锚点, 不重建mask(性能: mask重建是O(W*H))
                    // 释放鼠标时由s_curveMaskDirty的per-frame逻辑重建
                    // (#2756) overlay映射按参与层(visible||选中)顺序, 与sync谓词一致
                    auto&curves=g_overlay.currentCurves();
                    int ci=0;
                    for(int li=0;li<(int)ctx.layers.size();li++){
                        if(!curveLayerActive(ctx,li))continue;
                        for(auto&layerCurve:ctx.layers[li]->curveAnchors){
                            if(ci<(int)curves.size()&&layerCurve.size()==curves[ci].anchors.size()){
                                for(size_t ai=0;ai<layerCurve.size();ai++){
                                    curves[ci].anchors[ai].x=layerCurve[ai].x;
                                    curves[ci].anchors[ai].y=layerCurve[ai].y;
                                }
                            }
                            ci++;
                        }
                    }
                    s_curveMaskDirty=false; // 拖拽中不重建mask
                }
                ctx.markDirty();
            } // close else
        } // close if(lDown)
        break;
    case Tool::Hand:
        // 左键拖动 = 平移视图 (操作 g_viewer 的 offset)
        // 采用非编辑模式的绝对delta机制: 记录按下时的offset和鼠标位置, 每帧 offset = dragOff + delta
        // 绝对delta不依赖逐帧MouseDelta, 即使丢帧/鼠标移出图片也不会跳变或中断
        if(lDown){
            auto&v=g_viewer;
            if(!s_paint.painting){
                s_paint.painting=true;
                s_paint.lx=mx; s_paint.ly=my;
                s_paint.offX=v.offsetX; s_paint.offY=v.offsetY;
            } else {
                v.offsetX=s_paint.offX+(mx-s_paint.lx);
                v.offsetY=s_paint.offY+(my-s_paint.ly);
                v.targetOffsetX=v.offsetX; v.targetOffsetY=v.offsetY;
            }
        }
        break;
    case Tool::Curve:
        // 左键画线框: 由input_handler.cpp的LMB绘制逻辑统一处理
        // 不在此处重复实现(复用右键绘制曲线的完整代码路径)
        break;
    case Tool::None:
        // 非编辑状态: 左键拖动选中图层 (同Move工具)
        // lDown已包含dragTrack, 不再额外检查onImage
        if(lDown){
            if(!s_paint.painting){s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;}
            else{
                float dx=cx-s_paint.lx,dy=cy-s_paint.ly;s_paint.lx=cx;s_paint.ly=cy;
                if(l){l->offsetX+=dx;l->offsetY+=dy;}
                ctx.markDirty();
            }
        }
        break;
    default:break;
    }

    // (#2963) 像素放大镜全局化: 勾选(pixelZoom)或取色模式(含右键临时映射,
    // 此时currentTool仍为临时值)时, 任何工具显示取色器同款5x5放大窗口。
    // 取色器case内已poll+request(保持取色原时序); 其他工具在此驱动矢量层
    // GPU异步采样链(滞后1帧就绪)。
    if(ctx.cursor.pixelZoom||ctx.currentTool==Tool::Eyedropper){
        if(ctx.currentTool!=Tool::Eyedropper){
            vecPickPollDone();
            if(onImage&&inCanvas) vecPickRequest(ctx,ix,iy);
        }
        if(onImage&&inCanvas)
            drawPixelZoomCursor(ctx,dl,mx,my,ix,iy);
    }

    // 右键操作完成: 恢复实际currentTool (switch已用临时值分发完毕)
    // (#2952 R7) tick 登记的帧末工具切换优先生效(Esc→平移), 否则按 actualTool 恢复
    ctx.currentTool = (s_txToolAfterFrame >= 0) ? (Tool)s_txToolAfterFrame : actualTool;
    s_txToolAfterFrame = -1;

    // 鼠标释放处理 (面板外/图片区域内的正常释放)
    // 面板内释放已在函数开头处理(直接清除状态, 不提交快照)
    // 注意: Brush/Eraser的lRel已在switch内部处理(gpuPaintFinish+pushHistory)
    // 注意: 使用s_dragTool而非ctx.currentTool判断, 因为ctx.currentTool已被恢复为
    // 实际工具(actualTool), 而右键拖动时s_dragTool记录的是右键功能对应的工具
    if(lRel&&s_paint.gpuActive){
        s_paint.gpuActive=false; s_paint.gpuLayer=nullptr;
    }
    if(lRel&&s_paint.painting&&(s_dragTool==Tool::Move||s_dragTool==Tool::None)){
        s_paint.painting=false;
        s_curveMaskDirty=true; // 拖拽释放时重建curve mask
        pushHistorySnapshot(); // 移动操作入历史
    }
    if(lRel&&s_paint.painting&&s_dragTool==Tool::Hand){s_paint.painting=false;s_paint.gpuActive=false;s_paint.gpuLayer=nullptr;s_paint.gpuLayers.clear();}
    // Curve工具释放: 由input_handler.cpp的LMB释放逻辑统一处理(复用RMB代码)
    if(lRel&&s_sel.sel&&s_dragTool==Tool::SelectLasso){if(s_sel.lasso.size()>=6)selectLasso(ctx.selection,ctx.canvasW,ctx.canvasH,s_sel.lasso,ctx.selectionFeather);s_sel.sel=false;s_sel.lasso.clear();}
    if(lRel&&s_sel.sel&&s_dragTool!=Tool::SelectLasso){s_sel.sel=false;if(ctx.selection.hasSelection())pushHistorySnapshot();}

    // (#2830) 绑定线框模式: 不显示画笔光标;
    // (#14072-5) 强制显示系统箭头(画布区无ImGui窗口, ImGui会把OS光标隐藏,
    // 不强制箭头则环(已抑制)与鼠标双双消失无法操作)
    bool bindCursor=(ctx.currentTool==Tool::Brush&&ctx.brush.bindFrame);
    g_cursorState.arrowWanted=bindCursor&&onImage;
    // 环绘制意图在此求值(帧末 currentTool 已恢复为真实工具): 悬停画布 + 画笔/橡皮
    // → active; 其他情况由 editorArrowForced() 交还系统箭头(#2972 可见性不变量)
    if(onImage&&!bindCursor&&(ctx.currentTool==Tool::Brush||ctx.currentTool==Tool::Eraser)){
        bool er=ctx.currentTool==Tool::Eraser;
        float cursorR=(er?ctx.eraser.size:ctx.brush.size)*0.5f*g_viewer.scale;
        int shape=(int)(er?ctx.eraser.shape:ctx.brush.shape);
        // 压感笔接触中: 光标环实时反映压力调制后的实际dab半径
        // (#14524) 硬度线性插值(半径×pow(p,0.75(1-h))); 喷枪形状不受压感
        if (shape != 2) {
            float press = editorPenPressure();
            float h = std::clamp(er ? ctx.eraser.hardness : ctx.brush.hardness, 0.f, 1.f);
            if (press < 1.f)
                cursorR *= std::max(0.05f, std::pow(press, 0.75f * (1.f - h)));
        }
        // (#2678风主令) 画笔光标最小1像素 — 不论画布缩放/笔刷大小设置
        if (cursorR < 1.0f) cursorR = 1.0f;
        // 设置GPU反色光标状态 (由drawEditorCursorGPU在ImGui渲染后执行)
        g_cursorState.active=true;
        g_cursorState.sx=mx;
        g_cursorState.sy=my;
        g_cursorState.radius=cursorR;
        g_cursorState.shape=shape;
        g_cursorState.moveT=platformGetTime();   // 鼠标消息驱动的坐标更新时刻
    } else {
        g_cursorState.active=false;
    }
    // (#2678风主令·GPU统一光标) 帧钩子在函数调用后统一求值(所有提前return
    // 路径——面板/预览/窗口拖动/未加载——的active状态已定, 单点收敛无残留)
}

// (#2678风主令·终版) 硬件光标机制彻底删除 — 单色大光标驱动乱码(#12893)、
// 换代销毁显示句柄方块/消失(#12893)、SM_CXCURSOR尺寸上限三重不可靠。
// 画笔光标统一GPU反色环(backbuffer绘制, 任意尺寸, 最小1px); 箭头隐藏由
// WM_SETCURSOR按editorGpuCursorHidesArrow处理, 单一显示无双光标。
// GPU反色环绘制期隐藏系统箭头 — 仅在环"确实落在上屏目标"时才隐藏:
// active 只表示意图, 环可能被渲染门控/冻结帧/shader族缺席/目标RT无效跳过,
// 那时箭头也被隐藏 = 画布上无任何光标(#2972)
bool editorGpuCursorHidesArrow() {
    return g_cursorState.active && g_cursorState.painted;
}
// (#14072-5) 绑定线框模式画布区: GPU环已抑制, 须强制系统箭头;
// (#2972) 泛化: 悬停画布而环未上屏的任意帧(提前return/门控/绘制失败)同样强制
bool editorArrowForced() {
    if (g_cursorState.arrowWanted) return true;
    if (!g_cursorState.canvasHover) return false;
    if (g_cursorState.active && g_cursorState.painted) return false;
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (g && g->IO.WantCaptureMouse) return false;   // 面板/输入框自管光标
    return true;
}
// (#2880) 每帧无条件调用(renderFrame级, renderEditorPanels之后): GPU环期
// 箭头被WM_SETCURSOR设NULL隐藏 — 环结束(离开画布/切工具/预览/退出编辑)
// 时鼠标不动则WM_SETCURSOR不来, 箭头会一直隐藏: 转换帧显式恢复; 强制
// 箭头激活时同样显式设置。renderEditorPanels提前return路径(编辑器退出/
// 文档加载中/画布未就绪/layers空)不会运行handleCanvasInteraction, 残留
// active会让WM_SETCURSOR持续隐藏箭头 → 鼠标无光标无法操作, 此处强制清除。
void editorUpdateBrushCursorFrame() {
#ifdef _WIN32
    {
        auto& ctx = editorCtx();
        if (!isEditorActive() || ctx.canvasW <= 0 || ctx.layers.empty() ||
            !ctx.pendingImagePath.empty()) {
            g_cursorState.active = false;
            g_cursorState.arrowWanted = false;
            g_cursorState.painted = false;   // 本帧无环可画: 不得继续隐藏箭头
        }
    }
    // 单点决策(不依赖WM_SETCURSOR到达): 环在屏→NULL光标; 画布悬停而环未上屏→
    // 系统箭头。二者互斥, 保证任意帧画布上都有且只有一个可见光标(#2972)。
    static HCURSOR s_arrow = nullptr;
    static HCURSOR s_applied = nullptr;
    HCURSOR want = s_applied;
    if (editorGpuCursorHidesArrow()) want = nullptr;
    else if (editorArrowForced()) {
        if (!s_arrow) s_arrow = LoadCursor(nullptr, IDC_ARROW);
        want = s_arrow;
    }
    if (want != s_applied) { SetCursor(want); s_applied = want; }
#endif
}

// GPU反色光标: 在ImGui RenderDrawData之后调用, 直接在backbuffer上反色绘制
void drawEditorCursorGPU(){
    if(!g_cursorState.active){ g_cursorState.painted=false; return; }
    if(g_cursorState.radius < 1.0f){ g_cursorState.painted=false; return; }
    if(!render::g_backend){ g_cursorState.painted=false; return; }
    g_cursorState.painted = render::g_backend->drawInvertCursor(
        g_cursorState.sx, g_cursorState.sy, g_cursorState.radius, g_cursorState.shape);
    if (g_cursorState.painted) {
        g_cursorState.drawT = platformGetTime();   // env诊断: 光标最后一次绘制时刻
        g_cursorState.drawCount++;                 // env诊断: 上屏率由计数/时间算得
    }
}

// 光标显示且250ms内有鼠标移动 — 主循环据此解除帧率上限(逐鼠标消息跟手),
// 静止期恢复常规节律(弱机不空转烧GPU)。
bool editorCursorFollowing(){
    if(!g_cursorState.active) return false;
    double now = platformGetTime();
    return g_cursorState.moveT > 0.0 && (now - g_cursorState.moveT) < 0.25;
}

// 画布按住操作中(画笔/橡皮涂描、渐变拖动、选区框选) — 主循环据此解除帧率上限,
// 让光标与描边逐鼠标消息跟手(交互优先级高于节律/后台预加载)。
bool editorCanvasInteracting(){
    return s_paint.painting || s_sel.sel || s_grad.drag;
}
// ============================================================================
// 内联面板: 调光调色/滤镜/画布/AI (嵌入工具面板，非独立窗口)
// 在renderLeftPanel内调用，使用当前ImGui上下文

// ============================================================================
// 键盘快捷键 — 工具切换/退出由keybind系统(input_handler)处理
// 控制点操作(D删点/A加点)也通过keybind系统查询绑定 → 支持键鼠设置UI自定义
// 这里只处理需要访问编辑器私有状态的内部操作(Ctrl+Z/Y/A/C/X/V, 清除选区)
// ============================================================================
// 检查悬停控制点有效性 (编辑器模式, 供keybind分发调用)
static bool editorHoverCtrlPtValid(){
    return g_overlay.visible && g_overlay.hoverCurveIdx >= 0 &&
           g_overlay.hoverAnchorIdx >= 0 &&
           g_overlay.hoverCurveIdx < (int)g_overlay.currentCurves().size();
}
// D键(可自定义): 删除悬停控制点
bool editorDeleteHoverCtrlPoint(){
    if(!editorHoverCtrlPtValid())return false;
    // (#2880) 删除后鼠标吸附到该线框临近控制点(线框整条删除则不动)
    if(deleteCtrlPointWarpCursor(g_overlay.hoverCurveIdx,
                                 g_overlay.hoverAnchorIdx)){
        g_viewer.needsUpdate=true;
        // 置pending: 由per-frame curve-layer sync回写图层锚点后push统一历史
        // (锚点数减少→sync检测changed→mask重建→push, undo一步回到删除前)
        s_pendingCurveHistory=true;
        return true;
    }
    return false;
}
// A键(可自定义): 添加控制点(复制悬停锚点)
bool editorDuplicateHoverCtrlPoint(){
    if(!editorHoverCtrlPtValid())return false;
    if(g_overlay.duplicateControlPoint(g_overlay.hoverCurveIdx,
                                       g_overlay.hoverAnchorIdx)){
        g_viewer.needsUpdate=true;
        // 置pending: sync回写新增锚点后push统一历史
        s_pendingCurveHistory=true;
        return true;
    }
    return false;
}
// J键(可自定义): 截断悬停控制点所在线框(#2853 — 闭合→非闭合/非闭合→两段)
bool editorSeverHoverCtrlPoint(){
    if(!editorHoverCtrlPtValid())return false;
    int r=editorSeverCurveAtAnchor(g_overlay.hoverCurveIdx,
                                   g_overlay.hoverAnchorIdx);
    if(r==1){g_viewer.showToast(_("线框已截断"));g_viewer.needsUpdate=true;return true;}
    if(r==2){g_viewer.showToast(_("曲线已拆为两段"));g_viewer.needsUpdate=true;return true;}
    if(r==-2)g_viewer.showToast(_("该图层已锁定，无法截断"));
    else if(r==0)g_viewer.showToast(_("端点无法截断"));
    return false;
}
// (#2853) 截断线框 — 语义见 editor_ui.h 声明处注释
int editorSeverCurveAtAnchor(int curveIdx, int anchorIdx){
    auto&ctx=editorCtx();
    auto&curves=g_overlay.currentCurves();
    if(curveIdx<0||curveIdx>=(int)curves.size())return -1;
    if(anchorIdx<0||anchorIdx>=(int)curves[curveIdx].anchors.size())return -1;
    // 定位宿主层与层内曲线(展开序同syncOverlayFromCurveLayers)
    int hostLi=-1,hostCi=-1,oi=0;
    for(int li=0;li<(int)ctx.layers.size()&&hostLi<0;li++){
        if(!curveLayerActive(ctx,li))continue;
        Layer* l=ctx.layers[li].get();
        for(size_t ci=0;ci<l->curveAnchors.size();ci++){
            if(!layerCurveValid(l,ci))continue;   // (#2820) open曲线2锚点有效
            if(oi==curveIdx){hostLi=li;hostCi=(int)ci;break;}
            oi++;
        }
    }
    if(hostLi<0)return -1;
    Layer*host=ctx.layers[hostLi].get();
    // 锁定层不可改结构; 文字蒙版层eraseMask由renderTextToMask写入(截断不反映)
    if(host->locked||host->isTextMask)return -2;
    // 平行数组与curveAnchors一一对应(缺项补默认, 旧档防御)
    if(host->curveIsRect.size()<host->curveAnchors.size())
        host->curveIsRect.resize(host->curveAnchors.size(),false);
    if(host->curveInverted.size()<host->curveAnchors.size())
        host->curveInverted.resize(host->curveAnchors.size(),false);
    if(host->curveOpen.size()<host->curveAnchors.size())
        host->curveOpen.resize(host->curveAnchors.size(),0);
    if(host->curveStyles.size()<host->curveAnchors.size())
        host->curveStyles.resize(host->curveAnchors.size());
    auto&pts=host->curveAnchors[hostCi];
    int n=(int)pts.size();
    bool openFlag=host->curveOpen[hostCi]!=0;
    if(!openFlag){
        // 闭合→非闭合: 锚点环以截断点为起点重排, 尾部复制该点为首尾端点
        // (两份同位点互不连接 — 开放曲线不闭合回环)
        if(n<3)return 0;
        std::vector<Layer::CurvePt> rotated;
        rotated.reserve((size_t)n+1);
        for(int k=0;k<=n;k++)rotated.push_back(pts[(size_t)((anchorIdx+k)%n)]);
        pts=std::move(rotated);
        host->curveOpen[hostCi]=1;
        host->svgBypassDirty(hostCi);   // (#3039) 锚点重排=编辑 → 旁路置_dirty
        host->texDirty=true;
        host->maskTexDirty=true;
        host->invalidateMaskDirtyRect();
        host->markFullChange();
        ctx.markDirty();
        // 层=权威: 重建overlay+蒙版+选区(基线同步, 对账零操作)
        syncOverlayFromCurveLayers();
        // 置pending: 下一帧per-frame sync push统一历史(undo/redo生效)
        s_pendingCurveHistory=true;
        return 1;
    }
    // 非闭合→两段: 截断点复制为两段公共端点(第二段起点), 第二段同层
    // 紧随其后(矢量样式/反相/矩形标志继承; 图层内曲线顺序=遮盖顺序不变)
    if(n<3||anchorIdx==0||anchorIdx==n-1)return 0;   // 端点处无中段可拆
    bool isRect=host->curveIsRect[hostCi];
    bool invert=host->curveInverted[hostCi];
    Layer::VectorStyle vst=host->curveStyles[hostCi];
    std::vector<Layer::CurvePt> second(pts.begin()+anchorIdx,pts.end());
    pts.resize((size_t)anchorIdx+1);   // 第一段保留[0..anchorIdx]
    host->curveAnchors.insert(host->curveAnchors.begin()+hostCi+1,std::move(second));
    host->curveIsRect.insert(host->curveIsRect.begin()+hostCi+1,isRect);
    host->curveInverted.insert(host->curveInverted.begin()+hostCi+1,invert);
    host->curveOpen.insert(host->curveOpen.begin()+hostCi+1,1);
    host->curveStyles.insert(host->curveStyles.begin()+hostCi+1,vst);
    host->svgBypassDirty(hostCi);   // (#3039) 拆段=编辑 → 两段旁路均置_dirty
    host->svgBypassDirty(hostCi+1);
    host->texDirty=true;
    host->maskTexDirty=true;
    host->invalidateMaskDirtyRect();
    host->markFullChange();
    ctx.markDirty();
    syncOverlayFromCurveLayers();
    // 置pending: 下一帧per-frame sync push统一历史(undo/redo生效)
    s_pendingCurveHistory=true;
    return 2;
}
// 曲线修改通知(编辑器模式): 外部(右键菜单等)修改overlay曲线后调用
// 置pending, 由per-frame curve-layer sync回写图层锚点+mask重建后push统一历史
void editorNotifyCurveModifiedForHistory(){
    s_pendingCurveHistory=true;
}

// (#2855) 从层移除一条曲线(控制点合并用): 单有效曲线层走统一删层入口
// (linkHost非空时先把像素层调色关联从该层转移到linkHost=继承关联, 使
// 删除不再被"已关联图层"拒绝); 多曲线层删对应曲线(平行数组同步)。
// 返回: 2=整层已删除 1=层内曲线已移除(层保留) 0=删层被拒(锁定等)
static int removeCurveFromLayerForMerge(EditorContext &ctx, int li, int ci,
                                        Layer *linkHost) {
    Layer *cl = ctx.layers[li].get();
    if (!cl) return 0;
    int validCurves = 0;
    for (size_t k = 0; k < cl->curveAnchors.size(); k++)
        if (layerCurveValid(cl, k)) validCurves++;   // (#2820) open口径
    if (validCurves <= 1) {
        // 整层删除: 先把像素图层对该层的调色关联转移到linkHost(继承关联)
        if (linkHost && ctx.layerLinkedByAdjust(li)) {
            uint32_t deadId = cl->histId;
            for (auto &pl : ctx.layers) {
                if (!pl || pl->isCurveLayer || pl->isMaskLayer) continue;
                auto &links = pl->adjust.maskLinks;
                bool changed = false;
                for (uint32_t &id : links)
                    if (id == deadId) { id = linkHost->histId; changed = true; }
                if (changed) {   // 去重(linkHost可能已在链接集内)
                    std::sort(links.begin(), links.end());
                    links.erase(std::unique(links.begin(), links.end()), links.end());
                }
            }
        }
        return ctx.deleteLayer(li) ? 2 : 0;
    }
    cl->curveAnchors.erase(cl->curveAnchors.begin() + ci);
    if (ci < (int)cl->curveIsRect.size()) cl->curveIsRect.erase(cl->curveIsRect.begin() + ci);
    if (ci < (int)cl->curveInverted.size()) cl->curveInverted.erase(cl->curveInverted.begin() + ci);
    if (ci < (int)cl->curveOpen.size()) cl->curveOpen.erase(cl->curveOpen.begin() + ci);
    if (ci < (int)cl->curveStyles.size()) cl->curveStyles.erase(cl->curveStyles.begin() + ci);
    return 1;
}

// (#2855) 合并控制点 — 语义见 editor_ui.h 声明处注释
int editorMergeControlPoints(int srcCurve, int srcAnchor, int dstCurve,
                             int dstAnchor) {
    auto &ctx = editorCtx();
    auto &curves = g_overlay.currentCurves();
    if (srcCurve < 0 || srcCurve >= (int)curves.size() ||
        dstCurve < 0 || dstCurve >= (int)curves.size())
        return -1;
    if (srcAnchor < 0 || srcAnchor >= (int)curves[srcCurve].anchors.size() ||
        dstAnchor < 0 || dstAnchor >= (int)curves[dstCurve].anchors.size())
        return -1;
    // 展开序定位两条曲线的(层,层内曲线) — 同syncOverlayFromCurveLayers口径
    int srcLi = -1, srcCi = -1, dstLi = -1, dstCi = -1, oi = 0;
    for (int li = 0; li < (int)ctx.layers.size() && (srcLi < 0 || dstLi < 0);
         li++) {
        if (!curveLayerActive(ctx, li)) continue;
        Layer *l = ctx.layers[li].get();
        for (size_t ci = 0; ci < l->curveAnchors.size(); ci++) {
            if (!layerCurveValid(l, ci)) continue;   // (#2820) open口径
            if (oi == srcCurve) { srcLi = li; srcCi = (int)ci; }
            if (oi == dstCurve) { dstLi = li; dstCi = (int)ci; }
            oi++;
        }
    }
    if (srcLi < 0 || dstLi < 0) return -1;
    Layer *srcL = ctx.layers[srcLi].get(), *dstL = ctx.layers[dstLi].get();
    if (!srcL || !dstL) return -1;
    // 作用域(#2778口径)+文字蒙版: 源与目标均须"已选中且未锁定"非文字蒙版层
    auto scopeOk = [&](int li) {
        Layer *l = ctx.layers[li].get();
        return l && ctx.isLayerSelected(li) && !l->locked && !l->isTextMask;
    };
    if (!scopeOk(srcLi) || !scopeOk(dstLi)) return -2;
    // 平行数组与curveAnchors一一对应(缺项补默认, 旧档防御)
    auto alignMeta = [](Layer *l) {
        if (l->curveIsRect.size() < l->curveAnchors.size())
            l->curveIsRect.resize(l->curveAnchors.size(), false);
        if (l->curveInverted.size() < l->curveAnchors.size())
            l->curveInverted.resize(l->curveAnchors.size(), false);
        if (l->curveOpen.size() < l->curveAnchors.size())
            l->curveOpen.resize(l->curveAnchors.size(), 0);
        if (l->curveStyles.size() < l->curveAnchors.size())
            l->curveStyles.resize(l->curveAnchors.size());
    };
    alignMeta(srcL);
    alignMeta(dstL);
    // 层=权威: 几何取层锚点(拖拽锚点每帧已回写层; 拖动点并入目标位置后
    // 其原位置与结果无关)
    auto toGeom = [](Layer *l, int ci) {
        BezierCurve c;
        c.anchors.reserve(l->curveAnchors[ci].size());
        for (const auto &p : l->curveAnchors[ci]) c.anchors.push_back({p.x, p.y});
        c.open = (ci < (int)l->curveOpen.size()) && (l->curveOpen[ci] != 0);
        return c;
    };
    // (#14733风主令) 压力保真: 旧toPts丢压力→喷枪矢量图线框/曲线控制点
    // 合并后锚压力全部回落1(喷枪压力=浓度, 渲染端间距密度调制)→浓度大幅
    // 丢失根因。合并几何=原锚位置重排+合并点(dst位置, 位模式精确copy)→
    // 位置→原压力精确回查; 合并点承载双方浓度和(p_src+p_dst, 渲染端浓度=
    // 两控制点密度汇聚语义, 守恒偏保守方向); 非喷枪无浓度概念(压感[0,1])
    // 合并点=目标锚压力不加成。
    bool cross = (srcCurve != dstCurve);   // 展开序双射: 同overlay曲线=自合并
    bool mergeAir = srcCi < (int)srcL->curveStyles.size() &&
                    srcL->curveStyles[srcCi].shape == 2;
    std::unordered_map<uint64_t, float> pressMap;
    auto posKey = [](float x, float y) {
        uint64_t k; float xy[2] = {x, y};
        memcpy(&k, xy, sizeof(k));
        return k;
    };
    auto addCurvePress = [&](Layer *l, int ci) {
        if (!l || ci < 0 || ci >= (int)l->curveAnchors.size()) return;
        for (const auto &p : l->curveAnchors[ci])
            pressMap[posKey(p.x, p.y)] = p.pressure;
    };
    addCurvePress(srcL, srcCi);
    if (cross) addCurvePress(dstL, dstCi);
    float pSrc = (srcAnchor < (int)srcL->curveAnchors[srcCi].size())
                     ? srcL->curveAnchors[srcCi][srcAnchor].pressure : 1.f;
    const auto &dstArr = cross ? dstL->curveAnchors[dstCi]
                               : srcL->curveAnchors[srcCi];
    uint64_t dstKey = (dstAnchor < (int)dstArr.size())
                          ? posKey(dstArr[dstAnchor].x, dstArr[dstAnchor].y)
                          : 0;
    auto toPts = [&](const std::vector<ImVec2> &v) {
        std::vector<Layer::CurvePt> pts;
        pts.reserve(v.size());
        for (const auto &p : v) {
            uint64_t k = posKey(p.x, p.y);
            auto it = pressMap.find(k);
            float pr = 1.f;
            if (it != pressMap.end()) {
                pr = it->second;
                if (k == dstKey && mergeAir) pr += pSrc;   // 合并点=双方浓度汇聚
            }
            pts.push_back({p.x, p.y, pr});
        }
        return pts;
    };
    int result = 0;
    bool srcDeleted = false, dstDeleted = false;
    if (!cross) {
        // ---- 自合并 ----
        CtrlPtMergeGeom g;
        if (!ctrlPtMergeSelf(toGeom(srcL, srcCi), srcAnchor, dstAnchor, g))
            return 0;
        if (g.removeSrc) {
            int rm = removeCurveFromLayerForMerge(ctx, srcLi, srcCi, nullptr);
            if (rm == 0) return -2;   // 删层被拒(锁定/被关联)
            srcDeleted = (rm == 2);
            result = 4;
        } else {
            srcL->curveAnchors[srcCi] = toPts(g.main);
            srcL->curveOpen[srcCi] = g.mainOpen ? 1 : 0;
            srcL->curveIsRect[srcCi] = false;
            if (g.hasSecond) {   // 第二段紧随其后(属性/矢量样式继承)
                bool invert = srcL->curveInverted[srcCi];
                Layer::VectorStyle vst = srcL->curveStyles[srcCi];
                srcL->curveAnchors.insert(srcL->curveAnchors.begin() + srcCi + 1,
                                          toPts(g.second));
                srcL->curveIsRect.insert(srcL->curveIsRect.begin() + srcCi + 1, false);
                srcL->curveInverted.insert(srcL->curveInverted.begin() + srcCi + 1, invert);
                srcL->curveOpen.insert(srcL->curveOpen.begin() + srcCi + 1,
                                       g.secondOpen ? 1 : 0);
                srcL->curveStyles.insert(srcL->curveStyles.begin() + srcCi + 1, vst);
            }
            result = 3;
        }
    } else {
        // ---- 跨曲线/跨线框合并: 结果落源(前者)层, 目标曲线移除 ----
        std::vector<ImVec2> merged;
        bool mergedOpen = false;
        if (!ctrlPtMergeTwoCurves(toGeom(srcL, srcCi), srcAnchor,
                                  toGeom(dstL, dstCi), dstAnchor, merged,
                                  mergedOpen))
            return 0;
        // 1. 源层曲线=合并结果("参数用前者": 矢量样式/反相等保持源曲线;
        //    "不同图层合并到前者图层")
        srcL->curveAnchors[srcCi] = toPts(merged);
        srcL->curveOpen[srcCi] = mergedOpen ? 1 : 0;
        srcL->curveIsRect[srcCi] = false;
        // 2. 目标曲线移除(单有效曲线层删层+调色关联转移源层=继承关联;
        //    多曲线层删对应曲线)
        int rm = removeCurveFromLayerForMerge(ctx, dstLi, dstCi, srcL);
        if (rm == 0) return -2;
        dstDeleted = (rm == 2);
        result = mergedOpen ? 1 : 2;
    }
    // 3. 脏标志(被删层指针已悬空, 不再触碰)
    auto touchLayer = [](Layer *l) {
        if (!l) return;
        l->texDirty = true;
        l->maskTexDirty = true;
        l->invalidateMaskDirtyRect();
        l->markFullChange();
    };
    if (!srcDeleted) { touchLayer(srcL); srcL->svgBypassDirty(srcCi); }   // (#3039) 锚点重排=编辑
    if (cross && !dstDeleted && dstL != srcL) touchLayer(dstL);
    ctx.markDirty();
    // (#2778风主令) 线框变化完全更新关联像素图层的调光调色/滤镜/美颜
    // CPU/GPU缓存: 链接源层(或含悬空链接=被删层)的像素层整体失效 →
    // 下帧全管线重渲(新锚点/新范围)
    for (auto &pl : ctx.layers) {
        if (!pl || pl->isCurveLayer || pl->isMaskLayer || !pl->adjust.hasData) continue;
        bool related = false;
        for (uint32_t id : pl->adjust.maskLinks) {
            if ((!srcDeleted && id == srcL->histId) ||
                !ctx.findLayerByHistId(id)) { related = true; break; }
        }
        if (!related) continue;
        auto it = s_adjStates.find(pl.get());
        if (it != s_adjStates.end()) {
            it->second.prevInit = false;       // 参数/基线缓存失效→全管线重渲
            it->second.prevRangeSig = ~0ull;   // 范围签名强制不匹配
        }
        pl->texDirty = true;
    }
    // 层=权威: 重建overlay+蒙版+选区(基线同步, 对账零操作)
    syncOverlayFromCurveLayers();
    // 置pending: 下一帧per-frame sync push统一历史(undo/redo生效)
    s_pendingCurveHistory = true;
    return result;
}

// (#2778) 线框合并/去重作用域掩码 — 展开顺序与syncOverlayFromCurveLayers
// 一致(visible线框图层升序×层内curveAnchors序, ≥3锚点才进overlay)。
// 与overlay短暂失同步时未被赋值的mask元素保持0(不参与, 安全侧)。
bool editorCurveScopeMask(int hoverCurveIdx, std::vector<uint8_t>& mask,
                          int* hoverLayerIdx){
    auto&ctx=editorCtx();
    auto&curves=g_overlay.currentCurves();
    mask.assign(curves.size(),0);
    if(hoverLayerIdx)*hoverLayerIdx=-1;
    if(hoverCurveIdx<0||hoverCurveIdx>=(int)curves.size())return false;
    int oi=0;
    bool hoverOk=false;
    for(int li=0;li<(int)ctx.layers.size();li++){
        const Layer*l=ctx.layers[li].get();
        if(!l||!l->isCurveLayer||!l->visible)continue;   // curveLayerActive口径
        bool inScope=ctx.isLayerSelected(li)&&!l->locked;
        for(size_t ci=0;ci<l->curveAnchors.size();ci++){
            if(!layerCurveValid(l,ci))continue;   // (#2820) open曲线2锚点有效
            if(oi<(int)mask.size()){
                mask[oi]=inScope?1:0;
                if(oi==hoverCurveIdx){
                    if(inScope){hoverOk=true;if(hoverLayerIdx)*hoverLayerIdx=li;}
                }
            }
            oi++;
        }
    }
    return hoverOk;
}

// (#2778) 合并结果直接落地 — 事件驱动确定性同步(替代对账间接同步):
// 对账依赖"overlay锚点回写→mask重建"多环节时序, 面板未渲染/时序错位时
// 宿主层锚点未更新 → eraseMask仍是旧形状 → 调色范围与线框不符。
// 此处合并当帧直接改层, syncOverlayFromCurveLayers收尾(层=权威)。
bool editorApplyCurveMergeResult(const std::vector<BezierCurve>& before,
                                 const std::vector<BezierCurve>& after,
                                 int hostIdx, int hostLayerIdx){
    auto&ctx=editorCtx();
    if(hostLayerIdx<0||hostLayerIdx>=(int)ctx.layers.size())return false;
    if(hostIdx<0||hostIdx>=(int)before.size())return false;
    Layer*host=ctx.layers[hostLayerIdx].get();
    if(!host||!host->isCurveLayer)return false;
    // 锚点序列等值比较(CurvePt/ImVec2布局兼容, 各取float x/y)
    auto anchorsEq=[](const auto* a, const auto* b, size_t n)->bool{
        for(size_t k=0;k<n;k++)
            if(std::abs(a[k].x-b[k].x)>0.001f||std::abs(a[k].y-b[k].y)>0.001f)
                return false;
        return true;
    };
    auto matchIn=[&](const std::vector<ImVec2>& c, const std::vector<BezierCurve>& set){
        for(const auto&a:set)
            if(a.anchors.size()==c.size()&&anchorsEq(c.data(),a.anchors.data(),c.size()))
                return true;
        return false;
    };
    // 宿主新曲线(并集) = after中唯一不匹配before任何曲线者(旁观者锚点不变)
    const BezierCurve* hostNew=nullptr;
    for(const auto&a:after)
        if(!matchIn(a.anchors,before)){hostNew=&a;break;}
    if(!hostNew)return false;
    // absorbed = before中(宿主除外)不在after者(被吸收曲线)
    std::vector<std::vector<ImVec2>> absorbed;
    for(size_t i=0;i<before.size();i++){
        if((int)i==hostIdx)continue;
        if(!matchIn(before[i].anchors,after))absorbed.push_back(before[i].anchors);
    }
    // 宿主层内定位宿主曲线(与before[hostIdx]锚点精确匹配)
    int hostCi=-1;
    for(int ci=0;ci<(int)host->curveAnchors.size();ci++){
        const auto&lc=host->curveAnchors[ci];
        if(lc.size()==before[hostIdx].anchors.size()&&
           anchorsEq(lc.data(),before[hostIdx].anchors.data(),lc.size())){
            hostCi=ci;break;
        }
    }
    if(hostCi<0)return false;
    // (#14733风主令) 压力回查源: 宿主+被吸收曲线的层原锚(H合并布尔并集
    // 几何=原锚保留+新交点: 原锚位置容差匹配保压力浓度, 新交点无压力源
    // 默认1; 旧push_back({a.x,a.y})丢压力=喷枪浓度大幅丢失根因之一)
    std::vector<const std::vector<Layer::CurvePt> *> pressSrc;
    if (hostCi < (int)host->curveAnchors.size())
        pressSrc.push_back(&host->curveAnchors[hostCi]);
    for (const auto &ab : absorbed) {
        for (auto &pl : ctx.layers) {
            Layer *cl = pl.get();
            if (!cl || !cl->isCurveLayer || cl == host) continue;
            for (int ci = 0; ci < (int)cl->curveAnchors.size(); ci++) {
                const auto &c2 = cl->curveAnchors[ci];
                if (c2.size() == ab.size() &&
                    anchorsEq(c2.data(), ab.data(), c2.size())) {
                    pressSrc.push_back(&cl->curveAnchors[ci]);
                    break;
                }
            }
        }
    }
    auto pressOf = [&](float x, float y) -> float {
        for (const auto *src : pressSrc)
            for (const auto &p : *src)
                if (std::abs(p.x - x) <= 0.001f && std::abs(p.y - y) <= 0.001f)
                    return p.pressure;
        return 1.f;
    };
    // 1. 宿主层锚点/isRect/inverted更新为并集结果
    {
        auto&lc=host->curveAnchors[hostCi];
        lc.clear();
        lc.reserve(hostNew->anchors.size());
        for(const auto&a:hostNew->anchors)
            lc.push_back({a.x,a.y,pressOf(a.x,a.y)});
        if(hostCi<(int)host->curveIsRect.size())host->curveIsRect[hostCi]=hostNew->isRect;
        if(hostCi<(int)host->curveInverted.size())host->curveInverted[hostCi]=hostNew->inverted;
        host->svgBypassDirty(hostCi);   // (#3039) 布尔并集=锚点编辑 → 旁路置_dirty
    }
    // 2. absorbed匹配的层/曲线删除(单有效曲线层删层+调色关联转移宿主=继承关联;
    //    多曲线层删对应曲线)。宿主层曲线不在absorbed(登记排除)不受影响。
    for(int li=(int)ctx.layers.size()-1;li>=0;li--){
        Layer*cl=ctx.layers[li].get();
        if(!cl||!cl->isCurveLayer)continue;
        std::vector<int> cis;
        for(int ci=0;ci<(int)cl->curveAnchors.size();ci++){
            const auto&c2=cl->curveAnchors[ci];
            for(const auto&ab:absorbed)
                if(c2.size()==ab.size()&&anchorsEq(c2.data(),ab.data(),c2.size())){
                    cis.push_back(ci);break;
                }
        }
        if(cis.empty())continue;
        int validCurves=0;
        for(size_t ci=0;ci<cl->curveAnchors.size();ci++)if(layerCurveValid(cl,ci))validCurves++;  // (#2820) open口径
        if(validCurves<=1){
            // 整层删除: 先把像素图层对该层的调色关联转移到宿主(继承关联),
            // 删除不再被"已关联图层"拒绝
            if(ctx.layerLinkedByAdjust(li)){
                uint32_t deadId=cl->histId;
                for(auto&pl:ctx.layers){
                    if(!pl||pl->isCurveLayer||pl->isMaskLayer)continue;
                    auto&links=pl->adjust.maskLinks;
                    bool changed=false;
                    for(uint32_t&id:links)
                        if(id==deadId){id=host->histId;changed=true;}
                    if(changed){   // 去重(宿主可能已在链接集内)
                        std::sort(links.begin(),links.end());
                        links.erase(std::unique(links.begin(),links.end()),links.end());
                    }
                }
            }
            if(!ctx.deleteLayer(li))continue;   // 删除被拒(锁定等): 留给对账兜底
        }else{
            for(int k=(int)cis.size()-1;k>=0;k--){
                int ci=cis[k];
                cl->curveAnchors.erase(cl->curveAnchors.begin()+ci);
                if(ci<(int)cl->curveIsRect.size())cl->curveIsRect.erase(cl->curveIsRect.begin()+ci);
                if(ci<(int)cl->curveInverted.size())cl->curveInverted.erase(cl->curveInverted.begin()+ci);
                // (#2820) 合并去重移除曲线: open/样式同步移除
                if(ci<(int)cl->curveOpen.size())cl->curveOpen.erase(cl->curveOpen.begin()+ci);
                if(ci<(int)cl->curveStyles.size())cl->curveStyles.erase(cl->curveStyles.begin()+ci);
            }
            cl->texDirty=true;
            cl->maskTexDirty=true;
            cl->invalidateMaskDirtyRect();
            cl->markFullChange();
        }
    }
    host->texDirty=true;
    host->maskTexDirty=true;   // (#2778) 调色范围蒙版(eraseMask纹理)更新信号
    host->invalidateMaskDirtyRect();
    host->markFullChange();
    ctx.markDirty();
    // (#2778风主令) 线框变化完全更新关联像素图层的调光调色/滤镜/美颜
    // CPU/GPU信息: 链接宿主线框(或含悬空链接=被吸收层)的像素层, GPU渲染
    // 缓存(基线/参数/范围签名)整体失效 → 下帧全管线重渲(新锚点/新范围)
    for(auto&pl:ctx.layers){
        if(!pl||pl->isCurveLayer||pl->isMaskLayer||!pl->adjust.hasData)continue;
        bool related=false;
        for(uint32_t id:pl->adjust.maskLinks){
            if(id==host->histId||!ctx.findLayerByHistId(id)){related=true;break;}
        }
        if(!related)continue;
        auto it=s_adjStates.find(pl.get());
        if(it!=s_adjStates.end()){
            it->second.prevInit=false;       // 参数/基线缓存失效→全管线重渲
            it->second.prevRangeSig=~0ull;   // 范围签名强制不匹配
        }
        pl->texDirty=true;
    }
    // 3. (#2778风主令) 与加载路径完全统一: 同 notifyLayersChanged() 的
    // 完整 sync+当场rebuild(锚点→overlay→eraseMask→选区), 零特例
    syncOverlayFromCurveLayers();
    return true;
}

// (#2789/#13671) 分离线框: 把overlay线框拆成独立线框图层(插在宿主层正上方)并
// 单独选中; 线框已独占图层时仅单独选中该图层。映射按syncOverlayFromCurveLayers
// 同口径(可见线框图层升序×层内curveAnchors序, ≥3锚点才计入overlay)。
// 新图层继承宿主线框的isRect/inverted与图层级反选语义, 未锁定可编辑。
// 返回: 2=已分离(新图层=宿主idx+1, 已单独选中) 1=已独立仅单独选中该图层
//       0=拒绝(宿主锁定/文字蒙版层含多线框) -1=曲线不在可见线框图层内
int editorSeparateCurve(int curveIdx){
    auto&ctx=editorCtx();
    auto&curves=g_overlay.currentCurves();
    if(curveIdx<0||curveIdx>=(int)curves.size())return -1;
    int hostLi=-1,hostCi=-1,oi=0;
    for(int li=0;li<(int)ctx.layers.size();li++){
        if(!curveLayerActive(ctx,li))continue;
        Layer* l=ctx.layers[li].get();
        for(size_t ci=0;ci<l->curveAnchors.size();ci++){
            if(!layerCurveValid(l,ci))continue;   // (#2820) open曲线2锚点有效
            if(oi==curveIdx){hostLi=li;hostCi=(int)ci;break;}
            oi++;
        }
        if(hostLi>=0)break;
    }
    if(hostLi<0)return -1;
    Layer*host=ctx.layers[hostLi].get();
    int validCurves=0;
    for(size_t ci=0;ci<host->curveAnchors.size();ci++)if(layerCurveValid(host,ci))validCurves++;  // (#2820) open口径
    // 已独占图层: 只改选中集(选区/蒙版随选中变化重建, 结构不动)
    if(validCurves<=1){
        ctx.multiSelectIndices.clear();
        ctx.activeLayerIdx=hostLi;
        ctx.sanitizeSelection();
        syncOverlayFromCurveLayers();
        return 1;
    }
    // 锁定层不可改结构; 文字蒙版层eraseMask由renderTextToMask写入(拆分不反映)
    if(host->locked||host->isTextMask)return 0;
    std::vector<Layer::CurvePt> pts=host->curveAnchors[hostCi];
    bool isRect=(hostCi<(int)host->curveIsRect.size())&&host->curveIsRect[hostCi];
    bool invert=(hostCi<(int)host->curveInverted.size())&&host->curveInverted[hostCi];
    // (#2820) 非闭合标记与样式随曲线一起拆出(新层继承宿主该曲线样式)
    bool openFlag=(hostCi<(int)host->curveOpen.size())&&(host->curveOpen[hostCi]!=0);
    Layer::VectorStyle vst=(hostCi<(int)host->curveStyles.size())
        ?host->curveStyles[hostCi]:Layer::VectorStyle{};
    Layer*nL=ctx.addLayerAt(hostLi+1,ctx.uniqueLayerName(_("线框")));  // 新建即单选新层
    nL->isCurveLayer=true;
    nL->isVectorLayer=host->isVectorLayer;   // (#2820) 矢量图标记随拆分继承
    nL->inverted=host->inverted;   // 图层级反选(选区派生口径)与宿主一致
    nL->initEraseMask();
    nL->curveAnchors.push_back(std::move(pts));
    nL->curveIsRect.push_back(isRect);
    nL->curveInverted.push_back(invert);
    nL->curveOpen.push_back(openFlag?1:0);
    nL->curveStyles.push_back(vst);
    host->curveAnchors.erase(host->curveAnchors.begin()+hostCi);
    if(hostCi<(int)host->curveIsRect.size())host->curveIsRect.erase(host->curveIsRect.begin()+hostCi);
    if(hostCi<(int)host->curveInverted.size())host->curveInverted.erase(host->curveInverted.begin()+hostCi);
    if(hostCi<(int)host->curveOpen.size())host->curveOpen.erase(host->curveOpen.begin()+hostCi);
    if(hostCi<(int)host->curveStyles.size())host->curveStyles.erase(host->curveStyles.begin()+hostCi);
    host->texDirty=true;
    host->maskTexDirty=true;
    host->invalidateMaskDirtyRect();
    host->markFullChange();
    // 层=权威: 重建overlay曲线+各线框层eraseMask+选中派生选区(基线同步, 对账零操作)
    syncOverlayFromCurveLayers();
    return 2;
}

// 清除选区(editor_deselect行为, 供keybind分发调用)
void editorClearSelection(){
    auto&ctx=editorCtx();
    ctx.selection.clear();
    if(g_overlay.activeCurveOverride){
        g_overlay.activeCurveOverride->clear();
        g_overlay.resetInteraction();
    }
    for(auto&lyr:ctx.layers){
        if(lyr&&lyr->isCurveLayer){
            std::fill(lyr->eraseMask.begin(),lyr->eraseMask.end(),0);
            lyr->texDirty=true;
            lyr->markFullChange(); // undo增量: mask全清
        }
    }
    ctx.markDirty();
    // push延迟: overlay曲线清除后per-frame sync会删除对应curve图层,
    // 完成后由pending机制统一push(避免图层锚点与曲线数不一致的中间态快照)
    s_pendingCurveHistory=true;
}

static void handleKeys(){
    auto&ctx=editorCtx();ImGuiIO&io=ImGui::GetIO();
    // 文本输入焦点中(文件名输入框/文字工具): 跳过字符键, 防打字误触发快捷键
    if(io.WantTextInput)return;
    if(io.KeyCtrl){
        // 统一Undo/Redo: undoHistory()/redoHistory()同时恢复图层和曲线
        // edScale方案: 渲染端自动修正baseW/canvasW差异, 无需手动同步baseW
        if(ImGui::IsKeyPressed(ImGuiKey_Z)){
            if(io.KeyShift){redoHistory();}
            else{undoHistory();}
        }
        if(ImGui::IsKeyPressed(ImGuiKey_Y)){
            redoHistory();
        }
        if(ImGui::IsKeyPressed(ImGuiKey_A)){
            // Ctrl+A: 生成全图矩形线框 (覆盖整个图像的4角矩形curve)
            auto&curves=g_overlay.currentCurves();
            curves.push_back(makeRectCurve({{0,0},{1,0},{1,1},{0,1}}));
            g_overlay.resetInteraction();
            ctx.selection.selectAll(ctx.canvasW,ctx.canvasH);
            g_viewer.needsUpdate=true;
            // overlay→layer同步由per-frame sync自动处理(创建curve图层+pushHistorySnapshot)
            // (#2897风主令) 编辑器线框数据在图层(编辑器自有), 不落sidecar:
            // 旧g_overlay.save()是看图模式遗留, 会写看图数据/错写污染, 已删。
        }
        // Del键删除选区像素现由keybind系统统一处理(editor_delete_sel)
        // Ctrl+D清除选区也由keybind系统统一分发(editor_deselect →
        // editorClearSelection), 支持键鼠设置UI自定义
        // (#2734热键语义修复) Ctrl+C/X/V: 恒定操作选中像素图层(需求
        // #2734-9/10, 经editorCopy/Cut/PasteSelection wrapper) — 无像素
        // 内容时toast提示, 绝不回退操作曲线(旧"失败回退曲线"=误触发回退bug);
        // 仅当鼠标悬停在线框控制点上(hover锚点=明确的线框编辑意图)时
        // C/X/V才操作曲线。Del保持恒定删像素(hover删点=D键
        // delete_ctrl_point, hover删曲线=Shift+D delete_curve, 均不变)。
        bool hoverAnchor=g_overlay.visible&&g_overlay.hoverCurveIdx>=0&&
                         g_overlay.hoverAnchorIdx>=0;
        if(ImGui::IsKeyPressed(ImGuiKey_C)){
            if(hoverAnchor){g_overlay.copyCurves();g_viewer.showToast(_("已复制曲线"));}
            else if(!editorCopySelection())g_viewer.showToast(_("无可复制的像素内容"));
        }
        if(ImGui::IsKeyPressed(ImGuiKey_X)){
            if(hoverAnchor){g_overlay.cutCurves();g_viewer.showToast(_("已剪切曲线"));g_viewer.needsUpdate=true;s_pendingCurveHistory=true;}
            else if(!editorCutSelection())g_viewer.showToast(_("无可剪切的像素内容"));
        }
        if(ImGui::IsKeyPressed(ImGuiKey_V)){
            if(hoverAnchor){
                // 悬停控制点: 粘贴曲线到鼠标位置(跨进程线框导入在pasteCurves内)
                if(g_overlay.clipboard.empty()&&!curvesInSystemClipboard()){
                    g_viewer.showToast(_("无线框可粘贴"));
                }else{
                    auto&v=g_viewer;
                    float dispW=v.baseW*v.scale,dispH=v.baseH*v.scale;
                    float cx2=v.screenW*0.5f+v.offsetX,cy2=v.screenH*0.5f+v.offsetY;
                    ImVec2 mouseNorm=ImVec2((io.MousePos.x-cx2)/(dispW*0.5f),(io.MousePos.y-cy2)/(dispH*0.5f));
                    // 考虑旋转
                    float rotRad=(float)v.rotation*3.14159265358979f/180.f;
                    float rx=mouseNorm.x*cosf(rotRad)+mouseNorm.y*sinf(rotRad);
                    float ry=-mouseNorm.x*sinf(rotRad)+mouseNorm.y*cosf(rotRad);
                    if(g_overlay.pasteCurves(ImVec2(rx,ry))){g_viewer.showToast(_("已粘贴曲线"));g_viewer.needsUpdate=true;s_pendingCurveHistory=true;}
                }
            }else{
                // 像素粘贴: 内部剪贴板(跨进程导入)→选中像素图层;
                // 均空时系统剪贴板图像粘贴为新图层(透明无损+画布偏移meta)
                bool pastedInternal=false;
                // 跨进程: 系统剪贴板图像较本进程上次写入新 → 先导入s_clip
                importSystemImageIntoClip();
                if(s_clip.w>0){pasteSelection(ctx,s_clip);pastedInternal=true;}
                if(!pastedInternal){
                    // 无像素剪贴板: 系统剪贴板图像粘贴为新图层
                    std::vector<uint8_t> clipRgba;
                    int clipW=0,clipH=0,ox=0,oy=0;
                    if(cliputil::readImage(clipRgba,clipW,clipH,&ox,&oy)&&clipW>0&&clipH>0){
                        auto&ctx2=editorCtx();
                        auto* l=ctx2.addLayer(_("图层"),clipW,clipH);
                        std::memcpy(l->pixels.data(),clipRgba.data(),clipRgba.size());
                        l->offsetX=(float)ox;l->offsetY=(float)oy;
                        l->texDirty=true;
                        // 新粘贴层: 全内容(稀疏优化), 勿resetChangeRect
                        ctx2.currentTool=Tool::Move;
                        pushHistorySnapshot();
                        g_viewer.showToast(_("已粘贴剪贴板图像"));
                    }
                }
            }
        }
        if(ImGui::IsKeyPressed(ImGuiKey_I)&&io.KeyShift)invertSelection(ctx.selection);
    }
    // 控制点操作(D删点/A加点)已由keybind系统(input_handler)统一分发,
    // 调用本文件的editorDeleteHoverCtrlPoint/editorDuplicateHoverCtrlPoint,
    // 支持键鼠设置UI自定义键位
}

// 棋盘格背景由renderer.cpp在GPU层渲染, 此处无需额外绘制
static void drawCheckerboardBackground(){}

// ============================================================================
// 公开接口: 在renderFrame()内调用
// ============================================================================
// 通知图层结构变化(ora加载/外部修改), 从curve图层重建overlay
void notifyLayersChanged(){
    syncOverlayFromCurveLayers();
}

// 重置编辑器交互状态(工具切换时调用)
// 清除拖拽/绘画/选区等临时状态, 防止上个工具的残留状态干扰新工具
void editorResetInteractionState(){
    s_paint.painting=false; s_paint.gpuActive=false; s_paint.gpuLayer=nullptr;
    s_paint.gpuLayers.clear();
    // (#14080) 像素笔迹承载层孤儿清理(中断=弃层, 无历史无回读)
    // (#2878) 承载层=统一链vectorTex层: 释放RT防泄漏
    if(s_paint.strokeLayer){
        Layer* sl=s_paint.strokeLayer;
        s_paint.strokeLayer=nullptr;
        auto&ctx=editorCtx();
        sl->vectorStrokeLive=false;
        releaseLayerVectorTexture(*sl);
        for(size_t i=0;i<ctx.layers.size();i++){
            if(ctx.layers[i].get()==sl){ctx.deleteLayer((int)i);break;}
        }
        // (#2830) 恢复承载层创建前的选中态(同editorFinishPixelStroke)
        if(s_paint.preCarrierActive>=0&&
           s_paint.preCarrierActive<(int)ctx.layers.size()){
            ctx.activeLayerIdx=s_paint.preCarrierActive;
            ctx.multiSelectIndices=s_paint.preCarrierSel;
            ctx.sanitizeSelection();
        }
    }
    s_paint.preCarrierActive=-1; s_paint.preCarrierSel.clear();
    s_paint.origTargets.clear();
    s_paint.pxGrps.clear();
    s_sel.sel=false; s_sel.lasso.clear();
    s_grad.drag=false;
    editorVectorGradientCancel();   // (#2820/#14009-3) 矢量渐变填充拖拽随工具切换取消
    editorCleanupVectorStroke();    // (#2830) 矢量笔画中断: 弃孤儿笔迹承载层
    s_text.placing=true; // 文字工具默认放置模式
    s_rmbDrag=false; s_rmbMoved=false;
    s_dragActive=false;
    s_remDist=0.f;
    g_overlay.isDrawing=false; g_overlay.drawPoints.clear();
}

// GPU调光调色: 在renderEditorLayers之前调用
// 确保bg层GPU纹理已应用当前调色参数, 参数变化时持久化到fcc.json
// GPU实时调色 (需求#2734-6): 遍历所有有调色参数的图层, 各自维护基线纹理并渲染
// 参数来源=图层数据l->adjust(不再用全局ctx.adjustData), 不持久化到fcc.json
void editorPreRenderAdjust(){
    auto&ctx=editorCtx();
    if(!render::g_backend) return;
    // 清理已删除图层的悬挂状态
    for(auto it=s_adjStates.begin();it!=s_adjStates.end();){
        bool alive=false;
        for(auto&l:ctx.layers) if(l.get()==it->first){alive=true;break;}
        if(!alive){
            if(it->second.baseTex!=render::INVALID_TEX)
                render::g_backend->destroyTexture(it->second.baseTex);
            it=s_adjStates.erase(it);
        } else ++it;
    }
    bool anyRendered=false;
    for(auto&layer:ctx.layers){
        Layer*bg=layer.get();
        if(!bg||bg->w<=0||bg->h<=0||bg->isMaskLayer||bg->isCurveLayer) continue;
        if(bg->pixels.empty()) continue;
        auto&a=bg->adjust;
        AdjLayerState&st=s_adjStates[bg];
        // (#2678) 默认参数直通: 参数全默认时GPU纹理即正确内容, 跳过pipeline
        if(a.isDefault()) {
            if(!st.prevInit) { st.prev=a; st.prevInit=true; continue; }
            if(st.prev.isDefault()) continue;   // 稳态默认: 无事可做
            // 非默认→默认恢复: 继续走管线回写基线
        }
        int w=bg->w,h=bg->h;
        // 基线GPU纹理: 首次或尺寸变化时从pixels重建 (每图层独立基线)
        bool needRecreateBase=(st.baseTex==render::INVALID_TEX)||st.w!=w||st.h!=h;
        if(needRecreateBase){
            st.baseSnapshot=bg->pixels;   // 原始像素快照
            st.w=w; st.h=h;
            if(st.baseTex!=render::INVALID_TEX)
                render::g_backend->destroyTexture(st.baseTex);
            st.baseTex=render::g_backend->createStagingTexture(w,h);
            if(st.baseTex==render::INVALID_TEX) continue;
            render::g_backend->updateTextureSubData(st.baseTex,st.baseSnapshot.data(),0,0,w,h);
            st.prevInit=false;
        }
        // (#2749) 范围签名: 链接层身份×变换×反相×蒙版内容代数 — 关联线框/蒙版
        // 移动/缩放/旋转/编辑时实时重渲效果范围
        uint64_t rangeSig = 0;
        if (a.hasLinks()) {
            auto hashf = [](uint64_t& s, float f) {
                uint32_t b; std::memcpy(&b, &f, 4);
                s = (s ^ b) * 1099511628211ull;
            };
            for (Layer* ml : ctx.resolveAdjustMaskLayers(a)) {
                // 消费最新内容, 代数即时 (#2750: 蒙版层内容=RGBA像素纹理;
                // 线框层内容=eraseMask蒙版纹理)
                if (ml->isMaskLayer) { if (ml->texDirty) ml->uploadTexture(); }
                else if (ml->maskTexDirty) ml->uploadMaskTexture();
                uint64_t s = (uint64_t)ml->histId * 0x9E3779B97F4A7C15ull;
                hashf(s, ml->offsetX); hashf(s, ml->offsetY);
                hashf(s, ml->scaleX); hashf(s, ml->scaleY);
                hashf(s, ml->rotation);
                if (ml->inverted) s ^= 0x51ED270B;
                rangeSig = (rangeSig ^ s) * 1099511628211ull + (uint64_t)ml->maskRev + 1;
            }
        }
        // 检测参数是否变化
        bool changed=!st.prevInit;
        if(!changed){
            auto& p=st.prev;
            changed=a.hdr_exposure!=p.hdr_exposure||a.hdr_highlight!=p.hdr_highlight||a.hdr_shadow!=p.hdr_shadow||
                a.bc_brightness!=p.bc_brightness||a.bc_contrast!=p.bc_contrast||
                a.hsl_hue!=p.hsl_hue||a.hsl_saturation!=p.hsl_saturation||a.hsl_lightness!=p.hsl_lightness||
                a.levels_black!=p.levels_black||a.levels_white!=p.levels_white||a.levels_gamma!=p.levels_gamma||
                a.cb_temp!=p.cb_temp||a.cb_tint!=p.cb_tint||
                a.blur_radius!=p.blur_radius||a.sharpen_amount!=p.sharpen_amount||
                a.noise_amount!=p.noise_amount||a.vignette_amount!=p.vignette_amount||a.vignette_size!=p.vignette_size||
                a.film_amount!=p.film_amount||a.vintage_amount!=p.vintage_amount||
                a.scratch_seed!=p.scratch_seed||
                a.beauty_smooth!=p.beauty_smooth||a.beauty_whiten!=p.beauty_whiten||
                a.beauty_redden!=p.beauty_redden||a.beauty_sharpen!=p.beauty_sharpen||
                a.beauty_eye_brighten!=p.beauty_eye_brighten;
            // (#2749) 范围链接变化(增/删线框蒙版)也必须重渲, 否则GPU纹理残留旧范围结果
            if(!changed) changed = a.maskLinks != p.maskLinks;
            // (#2749) 关联蒙版内容变化(移动/编辑线框、涂抹蒙版)实时重渲范围
            if(!changed) changed = st.prevRangeSig != rangeSig;
        }
        // texDirty(上传会覆盖GPU纹理)时必须重新调色
        if(bg->texDirty) changed=true;
        if(!changed) continue;
        if(!ensureAdjTemps(w,h)) continue;

        // 复古划痕种子: 首次应用时生成(随图层数据持久化)
        if(a.vintage_amount>0.001f&&a.scratch_seed<=0.0f)
            ensureVintageScratchSeed(a);
        bool hasBlur=a.blur_radius>0.5f;
        bool hasBeautySmooth=a.beauty_smooth>0.001f;
        bool hasBeautyAdjust=(a.beauty_whiten>0.001f||a.beauty_redden>0.001f||
                              a.beauty_sharpen>0.001f||a.beauty_eye_brighten>0.001f);
        bool hasBeauty=hasBeautySmooth||hasBeautyAdjust;

        render::TexHandle bgTex=(render::TexHandle)bg->texHandle;
        if(bgTex==render::INVALID_TEX){
            bg->uploadTexture();
            bgTex=(render::TexHandle)bg->texHandle;
            if(bgTex==render::INVALID_TEX) continue;
        }
        // 公共参数组装
        auto fillAdjustParams=[&](){
            render::Backend::AdjustParams ap={};
            ap.hdrExposure=a.hdr_exposure; ap.hdrHighlight=a.hdr_highlight; ap.hdrShadow=a.hdr_shadow;
            ap.bcBrightness=a.bc_brightness; ap.bcContrast=a.bc_contrast;
            ap.hslHue=a.hsl_hue; ap.hslSaturation=a.hsl_saturation; ap.hslLightness=a.hsl_lightness;
            ap.levelsBlack=a.levels_black; ap.levelsWhite=a.levels_white; ap.levelsGamma=a.levels_gamma;
            ap.cbTemp=a.cb_temp; ap.cbTint=a.cb_tint;
            ap.sharpenAmount=a.sharpen_amount;
            ap.noiseAmount=a.noise_amount;
            ap.vignetteAmount=a.vignette_amount; ap.vignetteSize=a.vignette_size;
            ap.filmAmount=a.film_amount; ap.vintageAmount=a.vintage_amount;
            ap.scratchSeed=a.scratch_seed;
            ap.imgW=(float)w; ap.imgH=(float)h;
            return ap;
        };
        // GPU调色pipeline: 1.可选模糊 2.调色 3/4.美颜磨皮+调色 → bgTex
        // (#2749) 有范围链接(线框/蒙版并集)时管线结果先落tempC, 再与基线按并集合成到bgTex
        bool useMask=a.hasLinks() && !ctx.resolveAdjustMaskLayers(a).empty();
        render::TexHandle src=st.baseTex;
        if(hasBlur){
            render::g_backend->applyBlurPass(st.baseTex,s_adjTempTexA,w,h,a.blur_radius,0);
            render::g_backend->applyBlurPass(s_adjTempTexA,s_adjTempTexB,w,h,a.blur_radius,1);
            src=s_adjTempTexB;
        }
        render::TexHandle adjustDst=hasBeauty?s_adjTempTexA:(useMask?s_adjTempTexC:bgTex);
        render::g_backend->applyAdjustments(src,adjustDst,w,h,fillAdjustParams());
        render::TexHandle result=adjustDst;
        if(hasBeauty){
            render::TexHandle beautySrc=adjustDst;
            if(hasBeautySmooth){
                render::g_backend->applyBeautySmooth(adjustDst,s_adjTempTexB,w,h,a.beauty_smooth);
                beautySrc=s_adjTempTexB;
            }
            render::Backend::BeautyParams bp={};
            bp.smooth=a.beauty_smooth;
            bp.whiten=a.beauty_whiten;
            bp.redden=a.beauty_redden;
            bp.sharpen=a.beauty_sharpen;
            bp.eyeBrighten=a.beauty_eye_brighten;
            bp.imgW=(float)w; bp.imgH=(float)h;
            render::g_backend->applyBeautyAdjust(beautySrc,useMask?s_adjTempTexC:bgTex,w,h,bp);
            result=useMask?s_adjTempTexC:bgTex;
        }
        if(useMask){
            int bl=blendAdjustInRange(ctx,bg,bgTex,st.baseTex,result);
            if(bl<0){ bg->texDirty=true; ctx.markSceneDirtyFull(); continue; }  // PS未就绪: 下帧重跑
            if(bl==0) render::g_backend->copyTexture(bgTex,result);   // 链接层无蒙版=等效不限范围
        } else if(result!=bgTex){
            render::g_backend->copyTexture(bgTex,result);
        }
        bg->texDirty=false;   // GPU已直接写入纹理, 无需重新上传
        bg->invalidateDirtyRect();
        a.hasData=!a.isDefault();
        st.prev=a;
        st.prevInit=true;
        st.prevRangeSig=rangeSig;   // (#2749) 记录范围签名(蒙版代数)
        st.gpuDirty=true;     // 标记GPU纹理已修改, 需要时回读
        anyRendered=true;
    }
    if(anyRendered){
        ctx.compositeDirty=true;
        ctx.markSceneDirtyFull();   // (#2678保留模式) 纹理内容已变 → 场景全量重画
    }
}

// GPU调色像素回读到pixels (合成/保存前调用): 所有gpuDirty图层
void editorSyncGpuPixels(){
    if(!render::g_backend) return;
    auto&ctx=editorCtx();
    if(s_adjStates.empty()) return;
    waitForEditorFullBase();
    for(auto&layer:ctx.layers){
        Layer*bg=layer.get();
        if(!bg||bg->w<=0||bg->h<=0) continue;
        // 参数未应用(#2746语义): pixels保持原始像素, 调色效果只存在于GPU预览纹理与
        // 图层数据fcc_adjust — 回读会把效果烘进pixels, 保存后与参数重复起效
        if(!bg->adjust.isDefault()) continue;
        auto it=s_adjStates.find(bg);
        if(it==s_adjStates.end()||!it->second.gpuDirty) continue;
        if(bg->pixels.empty()) continue;   // 底图GPU画布补齐在飞期: 无CPU像素可同步
        render::TexHandle tex=(render::TexHandle)bg->texHandle;
        if(tex==render::INVALID_TEX) continue;
        render::g_backend->readbackTexture(tex,bg->pixels.data(),0,0,bg->w,bg->h);
        bg->markFullChange();   // undo增量: GPU调色全图回读
        it->second.gpuDirty=false;
    }
}


void cleanupEditorUIResources(){
    // (#2880) 退出编辑模式即时复位画笔光标: 清残留状态+显式恢复系统箭头
    // (renderFrame级帧钩子为兜底; 此处保证退出当帧鼠标即有光标 — 鼠标不动
    // 时WM_SETCURSOR不来, 依赖帧钩子会晚一拍)
    g_cursorState.active = false;
    g_cursorState.arrowWanted = false;
    g_cursorState.painted = false;
    g_cursorState.canvasHover = false;
#ifdef _WIN32
    SetCursor(LoadCursor(nullptr, IDC_ARROW));
#endif
    lstResetGesture(); // drop stale layer-list gesture/fling state
    if (s_selTex != render::INVALID_TEX && render::g_backend) {
        render::g_backend->destroyTexture(s_selTex);
        s_selTex = render::INVALID_TEX;
    }
    s_selTexW = 0; s_selTexH = 0; s_selTexVersion = 0;
    if (s_rangeClipTex != render::INVALID_TEX && render::g_backend) {
        render::g_backend->destroyTexture(s_rangeClipTex);
        s_rangeClipTex = render::INVALID_TEX;
    }
    s_paint.gpuLayers.clear();
    cleanupBrushPreviewCache();
    cleanupShapeIconCache();
    // 清理GPU调光调色资源 (每图层基线map + 共用临时纹理)
    invalidateAdjustBaseline();
    if (s_adjTempTexA != render::INVALID_TEX && render::g_backend) {
        render::g_backend->destroyTexture(s_adjTempTexA);
        s_adjTempTexA = render::INVALID_TEX;
    }
    if (s_adjTempTexB != render::INVALID_TEX && render::g_backend) {
        render::g_backend->destroyTexture(s_adjTempTexB);
        s_adjTempTexB = render::INVALID_TEX;
    }
    s_adjTempW = 0; s_adjTempH = 0;
}

void renderEditorPanels(){
    if(!isEditorActive())return;
    if(!ensureEditorInitialized())return;
    {
        // 消费元数据导入队列(工作线程对话框完成后的字节落地)
        drainMetadataImportQueue();
        // 加载完成→刷新目标文件基线(检测路径=面板路径空则原始路径)
        static std::string s_baselinePath;
        auto& c = editorCtx();
        std::string target = s_saveAsPath.empty() ? c.sourceImagePath : s_saveAsPath;
        if (target != s_baselinePath) {          // 新文件进入编辑器(路径变化)时记录基线
            s_baselinePath = target;
            refreshTargetBaseline(target);
        }
    }
    auto&ctx=editorCtx();
    if(ctx.canvasW<=0||ctx.layers.empty())return;
    // (#3011) 前景色→焦点文本项颜色实时跟随(风主令): 任意途径修改前景色(调色板/
    // 拾色器/交换/预设/RPC等)时, 正在输入的文本框(focusTextItem)文字颜色同步改
    // 变并重烘焙。帧首轮询=全路径覆盖(4字节memcmp开销可忽略); 连续拖动由
    // pushTextOp 同项 coalesce 并为一步 undo。
    {
        static uint8_t s_lastFg[4]={0,0,0,0}; static bool s_fgInit=false;
        if(!s_fgInit){ memcpy(s_lastFg,ctx.brush.color,4); s_fgInit=true; }
        if(memcmp(s_lastFg,ctx.brush.color,4)!=0){
            memcpy(s_lastFg,ctx.brush.color,4);
            fccedit::TextItem* fi=ctx.focusTextItem();
            if(fi&&memcmp(fi->color,ctx.brush.color,4)!=0){
                Layer* fl=(ctx.textParams.focusLayer>=0&&
                           ctx.textParams.focusLayer<(int)ctx.layers.size())
                          ?ctx.layers[ctx.textParams.focusLayer].get():nullptr;
                fccedit::TextItem before=*fi;
                memcpy(fi->color,ctx.brush.color,4);
                txPushEditOp(ctx.textParams.focusLayer,ctx.textParams.focusItem,
                             before,*fi);
                if(fl)rebakeTextLayer(fl);
                ctx.markDirty(); g_viewer.needsUpdate=true;
            }
        }
    }
    // (#2955) 页归属工程: 页面缩略图提取收割/发起 + 保存完成后的惰性源重映射
    pollPageThumbs(ctx);
    // (#2974) 动画模式: 帧图层缩略图收割/发起(未展开帧组的画面预览)
    pollFrameThumbs(ctx);
    // (#3052) 图层继承每帧对账(#2921 maskVecSig幂等模式): 上游变且自身未变→跟随
    // 拷贝; 自身变→保留差异; 双方相等→恢复跟随; 目标失联→清继承(数据保留)
    // (#3318) 返回true=跟随同步发生(内容/摆放/外观): 层锚点已变 → 须层=权威重建
    // overlay, 否则每帧overlay→层回写覆盖跟随结果
    if(editorInheritSync(ctx)) syncOverlayFromCurveLayers();
    // (#2960/#15065) 增量页图层收割: 片段并入后层=权威 → 同步线框overlay重建
    if(pollPageLayers(ctx)) syncOverlayFromCurveLayers();
    // (#2960/#15078) 待补选页收割: 页行点击时该页无层数据(懒加载), #pgN片段并入
    // (或提取失败仅剩背景层)后递归全选该页全部图层+置可见; 活动层=该页顶层
    if(!ctx.pendingSelectPages.empty()){
        // (#15099-5/#15109) 两遍收割: 先处理整页(toggle/exclusive)条目并在此时清空选中集,
        // 再按 range 条目扩区间 — exclusive 不得吞掉 range 语义(否则沿途页面层全遗漏)
        std::set<int> ready;
        const bool wasExclusive=ctx.pendingSelectExclusive;   // (#15099-4) 复位前取快照
        auto stateOf=[&](int p,int&top,int&bot)->bool{   // true=该页已到层(或提取失败)可收割
            top=-1; bot=-1; int cnt=0; bool real=false;
            for(int k=(int)ctx.layers.size()-1;k>=0;k--){
                Layer*pl=ctx.layers[k]?ctx.layers[k].get():nullptr;
                if(!pl)continue;
                if((pl->page>=0?pl->page:ctx.pdfEditPage)!=p)continue;
                cnt++;
                if(!pl->pageBgStratum)real=true;
                if(top<0)top=k;   // 首见(最大索引)=该页顶层
                bot=k;            // 末见(最小索引)=该页最低栈索引
            }
            if(!cnt)return false;
            return real||ctx.pageFragFailed.count(p)>0;
        };
        for(auto&kv:ctx.pendingSelectPages){ int t,b; if(stateOf(kv.first,t,b))ready.insert(kv.first); }
        bool cleared=!ctx.pendingSelectExclusive;
        for(auto&kv:ctx.pendingSelectPages){          // pass1: 整页全选/toggle(同Ctrl点击)
            if(!ready.count(kv.first)||kv.second)continue;
            if(!cleared){ctx.multiSelectIndices.clear(); cleared=true;}
            int top,bot; stateOf(kv.first,top,bot);
            for(int k=0;k<(int)ctx.layers.size();k++){
                Layer*pl=ctx.layers[k]?ctx.layers[k].get():nullptr;
                if(!pl)continue;
                if((pl->page>=0?pl->page:ctx.pdfEditPage)!=kv.first)continue;
                ctx.multiSelectIndices.insert(k);   // (#15184) 只补选中不写子层visible
            }
            // (#15099-3) active 只在"独占整页"路径切到该页顶层; 多选连选(Ctrl/Shift/链条,
            // 非独占)不得随各页到达先后跳显示页 — 保持原锚点显示页
            if(top>=0&&ctx.pendingSelectExclusive)ctx.activeLayerIdx=top;
        }
        for(auto&kv:ctx.pendingSelectPages){          // pass2: range 区间(两端整页含入)
            if(!ready.count(kv.first)||!kv.second)continue;
            int top,bot; stateOf(kv.first,top,bot);
            const int anchor=ctx.activeLayerIdx>=0?ctx.activeLayerIdx:top;
            // (#15109/#15099-2) 与即时路径同口径: 目标页在锚点上方时下界须取该页最低
            // 栈索引, 否则只选到目标页顶层而遗漏其下方子图层
            const int lo=std::min(pgRangeLo(ctx,anchor),bot),hi=std::max(anchor,top);
            for(int k=lo;k<=hi;k++)ctx.multiSelectIndices.insert(k);
            // (#15184风主令) 收割只补递归选中, 不递归改子层 visible — 显示由
            // activeLayerIdx=currentEditPage 联动独显(组级 groupHidden)完成;
            // Ctrl(非独占)路径与已加载页同口径=只选中不显示(suppress 保持现状)
        }
        for(int p:ready)ctx.pendingSelectPages.erase(p);
        if(ctx.pendingSelectPages.empty()){ctx.pendingSelectExclusive=false;ctx.markDirty();}
        // (#15099-4"点击未加载页面图层, 之前选中的页面没有折叠/隐藏/取消选中") 独显抑制
        // 判定必须用复位前的 exclusive: 上面把 pendingSelectExclusive 复位后恒 false,
        // 使独占整页路径(普通页行点击)也被置 suppress → 显示页切换时跳过
        // setDisplayPageExclusive(组级独显) → 旧页组保持显示(面板继续展开、画面继续叠加)。
        if(!ready.empty()&&!wasExclusive)s_suppressAutoExclusive=true;
        syncOverlayFromCurveLayers();
        g_viewer.needsUpdate=true;
    }
    editorPollLazySourceRefresh();
    // 主线程drain导入队列(对话框线程只入队; 每帧限量渐进导入)
    editorDrainImportQueue(4);
    handleKeys();
    editorAutoBackup();
    // 棋盘格背景底色 (在合成图像之下)
    drawCheckerboardBackground();
    // 将编辑器合成纹理显示在图片位置 (覆盖原始图片)
    // 这里通过renderCanvasInteraction处理鼠标操作
    handleCanvasInteraction();
    editorSyncBrushBoundEdges();   // (#2830) 绑定期画笔参数实时同步到已绑定边线
    editorBrushHistoryTick();      // (#2862) 历史画笔20秒规则检查(参数保持20秒未修改→入队)
    // (#2880) 光标帧钩子已提升到renderFrame级无条件调用(renderer.cpp):
    // 本函数提前return路径(文档加载中/画布未就绪/layers空)不再漏跑
    // 左右面板
    renderLeftPanel();
    renderRightPanel();
    // 面板交换检测
    checkPanelSwap();

    // 退出保存确认对话框 — 独立居中窗口, 不依赖ImGui popup机制
    if(s_showSaveDialog){
        auto& ctx=editorCtx();
        // (#15137) 显示路径与实际写入目标分开的两个口径:
        //  - 保存动作目标 = 工具面板路径(空→工程路径 ctx.sourceImagePath); PDF 等插件编辑源
        //    工程经插件写回原源文件(v47/#2938), 实测确实写到 test.pdf。
        //  - 对话框显示 = 用户文档路径 editorDocPath()(工程带 fcc_edit_source 时=原源文件),
        //    否则显示的是转换产出的缓存 .fcc(D:\...\t\.fcc_cache\test.fcc)=风主实测路径错误。
        std::string exitSavePath = s_saveAsPath.empty() ? ctx.sourceImagePath : s_saveAsPath;
        const std::string srcPath = s_saveAsPath.empty() ? editorDocPath() : s_saveAsPath;
        // 自适应宽度: 取 提示文本/原图路径/按钮行 中最宽, 限制不超过屏幕
        // 按钮行按文字实测宽度(语言切换长文字不截断)
        float padX=ImGui::GetStyle().WindowPadding.x*2.f;
        float fpad=ImGui::GetStyle().FramePadding.x*2.f;
        float textW=ImGui::CalcTextSize(_("是否保存对图片的修改？")).x;
        float btnRowW=ImGui::CalcTextSize(_("保存")).x+fpad
                     +ImGui::CalcTextSize(_("不保存")).x+fpad
                     +ImGui::CalcTextSize(_("取消")).x+fpad+20.f;
        float pathW=srcPath.empty()?0.f:ImGui::CalcTextSize(srcPath.c_str()).x;
        float contentW=std::max(std::max(textW,btnRowW),pathW);
        float dlgW=contentW+padX;
        float maxW=std::max(240.f,g_viewer.screenW-24.f);
        if(dlgW>maxW)dlgW=maxW;
        if(dlgW<320.f)dlgW=320.f;
        // 定位到图片中心 (高度自适应, 用估算高度做屏幕clamp)
        float imgL,imgT,imgR,imgB;
        getImageRect(imgL,imgT,imgR,imgB);
        ImVec2 imgCenter((imgL+imgR)*0.5f,(imgT+imgB)*0.5f);
        float estH=140.f;
        float px=imgCenter.x-dlgW*0.5f, py=imgCenter.y-estH*0.5f;
        float maxX=std::max(4.f,g_viewer.screenW-dlgW-4.f);
        float maxY=std::max(4.f,g_viewer.screenH-estH-4.f);
        if(px<4.f)px=4.f;
        if(py<4.f)py=4.f;
        if(px>maxX)px=maxX;
        if(py>maxY)py=maxY;
        ImGui::SetNextWindowPos(ImVec2(px,py),ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(dlgW,0),ImGuiCond_Always); // 高度0=自适应内容
        if(ImGui::Begin(_("保存确认##EdSaveDlg"),nullptr,
            ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar)){
            bool saving = (s_exitSaveState == 1);
            ImGui::Text("%s",_("是否保存对图片的修改？"));
            ImGui::Separator();
            ImGui::Spacing();
            // 显示原图路径 (自动换行)
            if(!srcPath.empty()){
                ImGui::TextWrapped("%s",srcPath.c_str());
                ImGui::Spacing();
            }
            // 保存中: 窗口内提示"正在保存"+进度条, 按钮只剩"取消"(取消退出, 不取消保存)
            if(saving){
                float prog=editorGetSaveProgress();
                ImGui::Text("%s (%d%%)",_("正在保存..."),(int)(prog*100.f));
                ImGui::ProgressBar(prog,ImVec2(-1.f,0));
                ImGui::Spacing();
                float bw=ImGui::CalcTextSize(_("取消")).x+fpad; // 实测宽(长文字不截断)
                ImGui::SetCursorPosX((dlgW-bw)*0.5f);
                if(ImGui::Button(_("取消"),ImVec2(bw,0))){
                    s_exitSaveState=0;      // 取消退出(保存继续后台进行), 留在编辑模式
                    s_showSaveDialog=false;
                }
                ImGui::Spacing();
            } else {
            // 高版本 fcc 只读 — 对话框内提示 + 禁用"保存"(编辑器写功能禁用;
            // "不保存"仍可退出, "取消"留在编辑模式 — 无死锁)
            if (ctx.fcpReadOnly) {
                ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.25f, 1.0f), "%s",
                                   _("editor.fcp_newer_readonly"));
                ImGui::Spacing();
            }
            // 按钮行 (内容末尾=窗口底部; 各按钮实测宽, 语言切换不截断)
            float b1=ImGui::CalcTextSize(_("保存")).x+fpad,
                  b2=ImGui::CalcTextSize(_("不保存")).x+fpad,
                  b3=ImGui::CalcTextSize(_("取消")).x+fpad;
            float totalW=b1+b2+b3+20;
            ImGui::SetCursorPosX((dlgW-totalW)*0.5f);
            if (ctx.fcpReadOnly) ImGui::BeginDisabled();
            if(ImGui::Button(_("保存"),ImVec2(b1,0))){
                // 统一走工具面板"保存"异步流程: 填路径+异步保存(带进度动画)
                // 保存到工具面板路径(空则原始路径), 与显示的路径一致
                s_exitSaveState=1; // 进入等待保存完成状态
                editorUnifiedSave(exitSavePath);
            }
            if (ctx.fcpReadOnly) ImGui::EndDisabled();
            ImGui::SameLine(0,10);
            if(ImGui::Button(_("不保存"),ImVec2(b2,0))){
                s_showSaveDialog=false;
                exitEditor();
            }
            ImGui::SameLine(0,10);
            if(ImGui::Button(_("取消"),ImVec2(b3,0))){
                s_showSaveDialog=false;
            }
            ImGui::Spacing();
            }
        }
        ImGui::End();
        // 等待异步保存完成→自动退出编辑器 (每帧轮询)
        if(s_exitSaveState==1){
            if(!editorIsSaving()){
                s_exitSaveState=0;
                if(editorSaveSucceeded()){
                    s_showSaveDialog=false;
                    exitEditor(); // 保存成功, 退出编辑模式
                } else {
                    // 保存失败: 留在编辑模式(不丢未保存修改), 对话框回到初始三按钮态
                    s_saveFailToast=true;
                }
            }
        }
    }

    // 退出保存失败提示 (独立小窗口, 5秒自动消失)
    if(s_saveFailToast){
        s_saveFailToastTimer+=ImGui::GetIO().DeltaTime;
        if(s_saveFailToastTimer>5.f){ s_saveFailToast=false; s_saveFailToastTimer=0.f; }
        else {
            const char* msg=_("保存失败, 已保留编辑模式");
            float tw=ImGui::CalcTextSize(msg).x;
            float w=tw+ImGui::GetStyle().WindowPadding.x*2.f;
            ImGui::SetNextWindowPos(ImVec2((g_viewer.screenW-w)*0.5f,g_viewer.screenH*0.18f),ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(w,0));
            if(ImGui::Begin("##EdSaveFailToast",nullptr,
                ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoSavedSettings|
                ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoBackground)){
                ImGui::TextColored(ImVec4(1.f,0.6f,0.4f,1.f),"%s",msg);
            }
            ImGui::End();
        }
    }

    // 预设/历史/笔刷形状悬浮独立预览框 — 使用ForegroundDrawList保证始终在最上层
    if(s_hoveredHist >= 0 || s_hoveredPreset >= 0 || s_hoveredShape >= 0){
        static BrushPreviewCache s_hoverPreviewCache;
        float pvW=200.f, pvH=80.f;
        // (#2862) 历史按钮悬浮: 用该项自己的画笔参数与颜色;
        // 预设悬浮: 前景色自动使用当前前景色
        // (#2996风主令) 形状悬浮: 当前参数只改形状(透明度≡前景色alpha, 单次施加)
        // (#14072-4) 前景色透明通道参与(预设op×前景色alpha)
        float hSz=0, hHd=0, hOp=0; int hSh=0; const uint8_t* hCol=ctx.brush.color;
        if(s_hoveredHist >= 0){
            hSz=s_hoverHistEntry.sz; hHd=s_hoverHistEntry.hd;
            hOp=s_hoverHistEntry.op; hSh=s_hoverHistEntry.sh;
            hCol=s_hoverHistEntry.col;
        }else if(s_hoveredPreset >= 0){
            hSz=s_hoverPresetParams.sz; hHd=s_hoverPresetParams.hd;
            hOp=s_hoverPresetParams.op*ctx.brush.color[3]/255.f;
            hSh=s_hoverPresetParams.sh;
        }else{
            hSz=s_hoverShapeParams.sz; hHd=s_hoverShapeParams.hd;
            hOp=s_hoverShapeParams.op; hSh=s_hoverShapeParams.sh;
        }
        renderBrushPreviewTexture(s_hoverPreviewCache,
            hSz, hHd, hOp, 1.f, hSh, hCol, (int)pvW, (int)pvH, true);
        // 跟随鼠标定位: 显示在鼠标上方
        ImVec2 mp=ImGui::GetIO().MousePos;
        float px=mp.x+16.f, py=mp.y-pvH-16.f;
        if(px+pvW>g_viewer.screenW)px=mp.x-pvW-8.f;
        if(py<0)py=mp.y+16.f;
        // 用ForegroundDrawList绘制, 绕过窗口系统, 保证最上层显示
        ImDrawList*fg=ImGui::GetForegroundDrawList();
        ImVec2 pmin(px,py), pmax(px+pvW,py+pvH);
        // 背景: (#3021) 画布主色(半透明=棋盘格为底混合; 提取中=棋盘格)
        drawDomColorBgUnder(fg,pmin,pmax);
        if(s_hoverPreviewCache.tex != render::INVALID_TEX) {
            ImTextureID tid=toImTex(s_hoverPreviewCache.tex);
            if(tid) fg->AddImage(tid, pmin, pmax, ImVec2(0,0),ImVec2(1,1));
        }
        fg->AddRect(pmin,pmax,IM_COL32(100,100,110,200),3.f,1.f,0);
    }

    // AV1扩展安装提示窗口(保存fcp检测触发, 最后渲染保证最上层)
    renderAv1ExtPrompt();

    s_frameBuilt=true;
}

// ── 旧接口兼容 (主循环不再调用updateEditor, 但保留接口) ──
void updateEditor(){
    // 新架构: 不再独立管理ImGui帧，面板在renderFrame()内渲染
    // 此函数保留兼容但实际不执行帧管理
}
bool editorFrameBuilt(){return s_frameBuilt;}

// ============================================================================
// 编程绘画接口 — RPC/大模型远程绘画(与鼠标绘画同一GPU paintDabs路径)
// ============================================================================
int editorPaintStrokeProg(const std::vector<std::pair<float,float>>& pts,
                          const ProgStrokeParams& p, int layerIdx,
                          float outBBox[4]) {
    auto& ctx = editorCtx();
    if (!isEditorActive() || ctx.canvasW <= 0 || pts.empty()) return -1;
    if (!render::g_backend) return -1;

    // 目标图层: 指定索引(校验,单层)或自动选择(需求#2734-4/5: 选中且未锁定的所有像素图层)
    std::vector<Layer*> targets;
    render::TexHandle selTex = render::INVALID_TEX;
    uint64_t grp = ++s_strokeGroupCtr;
    if (layerIdx >= 0) {
        if (layerIdx >= (int)ctx.layers.size()) return -1;
        Layer* el = ctx.layers[layerIdx].get();
        if (!el || el->isCurveLayer) return -1;
        targets.push_back(el);
        selTex = getSelectionTexture();
    } else {
        // (#2750-4) 自动目标同鼠标绘画: 像素图层优先, 无则蒙版图层(直接涂改像素)
        targets = ctx.collectBrushTargets();
        if (targets.empty()) return -1;
        for (Layer* tl : targets) bakeAdjustForEdit(tl);   // 调色层先烘焙 (需求#2734-6)
        bool maskMode = targets[0]->isMaskLayer;
        selTex = getRangeClipTexture(ctx, maskMode);   // (#2740) GPU范围蒙版(蒙版模式仅线框限制)
    }

    float radius = p.size * 0.5f;
    // (#14072-1) 有效透明度=p.opacity单次施加(经#14072-8双向同步≡前景色
    // alpha; RPC只传color时在editor_rpc按color[3]派生opacity) — 再乘
    // p.color[3]=alpha²重复计算, 半透明色渲染暗淡
    float effOpacity = p.opacity;

    // (#2830/#2878) RPC像素stroke同鼠标绘画**统一链**(风主令: 所有模式共用
    // 渲染代码): 非擦除=editorBeginVectorStrokeLayer(vectorTex承载+直通显示)
    // +组序列→editorRenderLiveGrp全量渲染(与鼠标/矢量模式同一条链, RPC无
    // 压力语义=满压1), 结束时editorFinishPixelStroke合并回各目标层+回读;
    // 擦除保持直画(减alpha语义)
    Layer* carrier = nullptr;
    if (!p.eraser) {
        int insertIdx = layerIdx >= 0
            ? std::clamp(layerIdx + 1, 0, (int)ctx.layers.size())
            : std::clamp(ctx.activeLayerIdx + 1, 0, (int)ctx.layers.size());
        s_paint.preCarrierActive = ctx.activeLayerIdx;
        s_paint.preCarrierSel = ctx.multiSelectIndices;
        carrier = editorBeginVectorStrokeLayer(insertIdx, "pxStroke");
        if (!carrier) { s_paint.preCarrierActive = -1; s_paint.preCarrierSel.clear(); }
        else {
            s_paint.strokeLayer = carrier;
            s_paint.origTargets = targets;
            s_paint.clipTex = selTex;
            s_paint.gpuErase = false;
            s_paint.group = grp;
        }
    }
    std::vector<Layer*> paintTargets = carrier ? std::vector<Layer*>{carrier} : targets;

    // (#2878统一链) 组序列=渲染输入(与鼠标同口径: RPC点=外部采样序列直接
    // 入组, 同位置点合并压力累加)+一次全量渲染(=收尾渲染, 幂等)
    s_remDist = 0.f;
    s_accumDabs = 0.f;
    strokeBoundsBegin();
    uint8_t ec[4] = {0, 0, 0, 0 };
    const uint8_t* color = p.eraser ? ec : p.color;
    if (carrier) {
        s_paint.pxGrps.clear();
        s_paint.pxLiveSt = vectorStyleFromBrush(ctx);
        s_paint.pxLiveSt.size = p.size;
        s_paint.pxLiveSt.hardness = p.hardness;
        s_paint.pxLiveSt.opacity = effOpacity;
        s_paint.pxLiveSt.shape = (int)p.shape;
        memcpy(s_paint.pxLiveSt.color, color, 4);
        s_paint.idleT = 0.f;
        for (const auto& pt : pts)
            vecStrokeAddGrp(s_paint.pxGrps, pt.first, pt.second, 1.f);
        editorRenderLiveGrp(carrier, s_paint.pxGrps, s_paint.pxLiveSt,
                            selTex, ctx.channelMask());
    } else {
        gpuPaintSegmentMulti(paintTargets, pts[0].first, pts[0].second, pts[0].first, pts[0].second,
                             radius, p.hardness, effOpacity, color, p.eraser, 1.f, p.shape,
                             selTex);
    }
    strokeBoundsAdd(pts[0].first, pts[0].second, radius);
    for (size_t i = 1; i < pts.size(); i++) {
        if (!carrier) {
            gpuPaintSegmentMulti(paintTargets, pts[i-1].first, pts[i-1].second, pts[i].first,
                                 pts[i].second, radius, p.hardness, effOpacity, color,
                                 p.eraser, 1.f, p.shape, selTex);
        }
        strokeBoundsAdd(pts[i-1].first, pts[i-1].second, radius);
        strokeBoundsAdd(pts[i].first, pts[i].second, radius);
    }
    if (carrier) {
        // 承载层合并回各目标层(对齐层over合成/变换层统一链桶批次烧录)+逐目标
        // 回读(选中态恢复在editorFinishPixelStroke内)
        editorFinishPixelStroke();
    } else {
        for (Layer* tl : targets) gpuPaintEnd(tl, p.eraser, grp);
    }
    ctx.markDirty();
    // (#2830) 单笔单undo: flush在飞回读落地并按组push一次(同鼠标笔迹语义);
    // 直接pushHistorySnapshot会与flush的组push叠成双快照(undo一次无变化)。
    // 极端同步回退路径(无pending)flush不push, 此时补一次快照
    size_t pendBefore = s_pendingStrokes.size();
    editorFlushPendingStrokeReadbacks();
    if (pendBefore == 0 && s_pendingStrokes.empty())
        pushHistorySnapshotCore();

    if (outBBox) {
        if (s_strokeBoundsValid) {
            outBBox[0] = s_strokeMinX; outBBox[1] = s_strokeMinY;
            outBBox[2] = s_strokeMaxX; outBBox[3] = s_strokeMaxY;
        } else {
            outBBox[0] = outBBox[1] = outBBox[2] = outBBox[3] = 0;
        }
    }
    // 返回首个(最底层)目标图层索引(多层目标时为主目标)
    for (size_t i = 0; i < ctx.layers.size(); i++)
        if (ctx.layers[i].get() == targets[0]) return (int)i;
    return -1;
}

} // namespace editor