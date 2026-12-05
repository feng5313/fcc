// ============================================================================
// overlay_rpc.cpp — 属性线框 RPC 域 (fccRpcDispatch 第二部分)
//
// 需求: debug-server/lua 远程添加各种属性线框、修改各种参数(通过lua)。
// 坐标语义: 图像归一化坐标 [0,1]² (与 BezierCurve.anchors 一致; 左上原点,
//           x右y下; 与旋转无关 — 旋转是显示期变换, 存储坐标始终图像空间)。
//
// op 一览:
//   kinds        — ObjectKind 属性枚举表(ground/water/sky/prop/cloth/
//                  ornament/face/forest/grass, 含中文与英文名)
//   list         — 当前图片全部线框(kind/inverted/isRect/anchors/physics)
//   add          — {kind, points:[[x,y]...], rect?, inverted?, open?, physics?}
//                  rect=true: points=4角点 → makeRectCurve(直角贝塞尔16锚);
//                  否则 points≥3 → makeBezierCurve(闭合曲线锚点环);
//                  open=true: points≥2 → 非闭合曲线(首尾不连接, #2820口径)
//   remove       — {idx}                    删除指定线框
//   clear        — {}                        清空当前图片全部线框
//   copy         — {idx?}                    复制线框到剪贴板并写系统剪贴板
//                  (idx=单条, 缺省=全部; 跨fcc进程粘贴含全部属性参数)
//   paste        — {cx?, cy?}                粘贴剪贴板线框(中心偏移到cx,cy,
//                  归一化坐标缺省0.5,0.5; 系统剪贴板有更新的线框则先导入)
//   set_kind     — {idx, kind}               修改物体属性(地面/水面/天空...)
//   set_inverted — {idx, inverted}           反相(挖孔)开关
//   set_points   — {idx, points}             重设锚点集
//   sever        — {idx, anchor}             截断线框(#2853): 控制点处复制一份
//                  该点为首尾端点(互不连接) — 闭合→非闭合曲线(r=1); 非闭合→
//                  两段(r=2); 端点/锚点不足拒绝(r=0)。编辑器模式层=权威直改
//   merge        — {idx, anchor, target_idx, target_anchor} 合并控制点(#2855):
//                  与拖拽停留1秒同一实现, r=1两曲线并一/2两线框并一(figure-8)/
//                  3自合并/4退化整条删除; 0=拒绝(开闭混合/端点非首尾)
//   set_physics  — {idx, active?, massMult?, damping?, stiffness?, springK?}
//                                            线框独立物理参数
//   autofit      — {idx, tolerance?, feather?, precision?, mode?, semantic?}
//                  自动匹配轮廓(纯GPU N点并发魔术棒): mode 1=外扩(环外侧
//                  边界,默认) 0=收缩(环内侧边界); semantic 0=关闭/1,2,6,7,8
//                  =语义类别(缺省=按曲线物体属性自动); 成功写回新锚点并持久化
//   autofit_window — {idx} 程序化打开"自动匹配轮廓"调节窗口(脚本/测试入口)
//   autofit_set    — {tolerance?/feather?/precision?/mode?/semantic?} 调节窗口
//                  参数写入(与拖滑条同路径: 防抖→后台refit→主线程写回)
//   autofit_state  — 调节窗口当前参数+拟合状态(busy/ok/控制点数)读回
//   curve_physics  — {idx}/{close:true} 程序化打开/关闭"线框设置"窗口(F8
//                  #3071 测试入口; 正常路径=悬停控制点+E键/右键菜单)
//
// 线程: 任意线程入口 → fcc::mainThreadSync 主线程执行(g_overlay 非线程安全;
// 与 fbx_rpc.cpp 同款模式, 主循环卡顿时超时报错不挂死HTTP连接)。
// 修改后调用 noteCurvesExternallyModified() 强制下帧布料 rebuild(数量/
// 属性hash检测覆盖不到"同数量锚点修改"的场景) — 与手绘拖拽0.3s后rebuild
// 行为对齐, 无感知延迟差异。
// ============================================================================
#include "fcc_rpc.h"
#include "curve.h"
#include "env.h"
#include "settings_ui.h"   // settingsSave (physics.global持久化)
#include "viewer.h"
#include "softbody_render.h"
#include "main_dispatch.h"
#include "log.h"
#include "texture_cache.h"      // g_pixelCache (autofit像素源)
#include "image_decoder.h"      // decodeFileDownsampled / PixelData
#include "tex_limits.h"         // g_maxTextureSize (解码上限)
#include "photo_editor/editor.h" // 编辑器画布合成 (autofit像素源)
#include "photo_editor/editor_ui.h" // (#2853) editorSeverCurveAtAnchor(编辑器模式截断)

#include <nlohmann/json.hpp>
#include <cmath>
#include <cctype>
#include <cstring>
#include <mutex>
#include <vector>

using nlohmann::json;
using fcc::mainThreadSync;

namespace fccrpc {

// ---- kind 参数解析: 接受 int(0-8) 或字符串名(英文/中文) ----
static bool parseObjectKind(const json& args, ObjectKind& outKind) {
    if (args.contains("kind")) {
        const auto& k = args["kind"];
        if (k.is_number_integer()) {
            int v = k.get<int>();
            if (objectKindValid(v)) { outKind = (ObjectKind)v; return true; }
            return false;
        }
        if (k.is_string()) {
            std::string s = k.get<std::string>();
            // 小写化
            for (auto& c : s) c = (char)tolower((unsigned char)c);
            struct Pair { const char* name; ObjectKind kind; };
            static const Pair table[] = {
                {"ground", ObjectKind::Ground},     {"地面", ObjectKind::Ground},
                {"water", ObjectKind::Water},       {"水面", ObjectKind::Water},
                {"sky", ObjectKind::Sky},           {"天空", ObjectKind::Sky},
                {"prop", ObjectKind::Prop},         {"静物", ObjectKind::Prop},
                {"cloth", ObjectKind::Cloth},       {"布料", ObjectKind::Cloth},
                {"ornament", ObjectKind::Ornament}, {"挂饰", ObjectKind::Ornament},
                {"face", ObjectKind::Face},         {"人脸", ObjectKind::Face},
                {"forest", ObjectKind::Forest},     {"树林", ObjectKind::Forest},
                {"grass", ObjectKind::Grass},       {"草地", ObjectKind::Grass},
            };
            for (const auto& p : table) {
                if (s == p.name) { outKind = p.kind; return true; }
            }
            // 回退: 接受 overlay.kinds 返回的展示名(如"线框属性-地面")
            for (int k = 0; k < (int)ObjectKind::Count; k++) {
                std::string cn = objectKindKey((ObjectKind)k);
                for (auto& c : cn) c = (char)tolower((unsigned char)c);
                if (s == cn) { outKind = (ObjectKind)k; return true; }
            }
            return false;
        }
    }
    outKind = kDefaultObjectKind;   // 缺省=静物(与手绘默认一致)
    return true;
}

// ---- points 解析: [[x,y],...] → 归一化锚点(有限性校验) ----
static bool parsePoints(const json& args, std::vector<ImVec2>& out) {
    if (!args.contains("points") || !args["points"].is_array() ||
        args["points"].empty())
        return false;
    const auto& pts = args["points"];
    out.reserve(pts.size());
    for (const auto& p : pts) {
        if (!p.is_array() || p.size() < 2 || !p[0].is_number() ||
            !p[1].is_number())
            return false;
        float x = p[0].get<float>(), y = p[1].get<float>();
        if (!std::isfinite(x) || !std::isfinite(y)) return false;
        out.push_back({x, y});
    }
    return true;
}

static json curveToJson(int idx, const BezierCurve& c) {
    json j;
    j["idx"] = idx;
    j["kind"] = (int)c.objectKind;
    j["kind_name"] = objectKindKey(c.objectKind);
    j["inverted"] = c.inverted;
    j["isRect"] = c.isRect;
    j["open"] = c.open;   // (#2853) 非闭合曲线标记(截断线框产物)
    json anchors = json::array();
    for (const auto& a : c.anchors)
        anchors.push_back({a.x, a.y});
    j["anchors"] = std::move(anchors);
    j["anchor_count"] = (int)c.anchors.size();
    const auto& ph = c.physics;
    j["physics"] = {{"active", ph.active},
                    {"massMult", ph.massMult},
                    {"damping", ph.damping},
                    {"stiffness", ph.stiffness},
                    {"springK", ph.springK}};
    return j;
}

// 曲线变化+坐标信息(主线程内调用): 归一化bbox + 屏幕矩形 + 逐锚点屏幕坐标
// normalizedToScreen与渲染/命中测试同一换算(含旋转/翻转)。
static json curveChangeJsonMT(int idx, const BezierCurve& c, bool withAnchorsScreen) {
    json j = curveToJson(idx, c);
    auto& v = g_viewer;
    if (!c.anchors.empty() && v.dimsLoaded && v.baseW > 0) {
        float minX = c.anchors[0].x, minY = c.anchors[0].y;
        float maxX = minX, maxY = minY;
        for (const auto& a : c.anchors) {
            minX = std::min(minX, a.x); maxX = std::max(maxX, a.x);
            minY = std::min(minY, a.y); maxY = std::max(maxY, a.y);
        }
        j["bbox_norm"] = {minX, minY, maxX, maxY};
        float cx = v.screenW * 0.5f + v.offsetX;
        float cy = v.screenH * 0.5f + v.offsetY;
        float dispW = v.baseW * v.scale, dispH = v.baseH * v.scale;
        float sMinX = 1e30f, sMinY = 1e30f, sMaxX = -1e30f, sMaxY = -1e30f;
        json anchorsScr = json::array();
        for (const auto& a : c.anchors) {
            ImVec2 s = normalizedToScreen(a, cx, cy, dispW, dispH,
                                          (float)v.rotation, v.flipHRendered());
            sMinX = std::min(sMinX, s.x); sMaxX = std::max(sMaxX, s.x);
            sMinY = std::min(sMinY, s.y); sMaxY = std::max(sMaxY, s.y);
            if (withAnchorsScreen) anchorsScr.push_back({s.x, s.y});
        }
        j["screen_rect"] = {sMinX, sMinY, sMaxX - sMinX, sMaxY - sMinY};
        if (withAnchorsScreen) j["anchors_screen"] = std::move(anchorsScr);
        // 图片显示区(屏幕像素, 供截图比对)
        Env::JsonRef r;
        if (Env::instance().getJson("viewer.imgRect", r) && r.is_array() &&
            r.size() >= 4)
            j["img_rect"] = r;
    }
    return j;
}

bool rpcOverlay(const char* op, const json& args, json& out) {
    // ---- kinds: 属性枚举表(无需主线程) ----
    if (!strcmp(op, "kinds")) {
        json arr = json::array();
        for (int k = 0; k < (int)ObjectKind::Count; k++) {
            json e;
            e["id"] = k;
            e["cn"] = objectKindKey((ObjectKind)k);
            arr.push_back(std::move(e));
        }
        out["kinds"] = std::move(arr);
        out["default"] = (int)kDefaultObjectKind;
        return true;
    }

    // ---- list: 主线程快照(与update/渲染串行化) ----
    if (!strcmp(op, "list")) {
        json j = mainThreadSync<json>(
            [] {
                json j;
                j["image"] = g_overlay.currentImage;
                const auto& curves = g_overlay.currentCurves();
                json arr = json::array();
                for (size_t i = 0; i < curves.size(); i++)
                    arr.push_back(curveChangeJsonMT((int)i, curves[i], false));
                j["curves"] = std::move(arr);
                j["count"] = (int)curves.size();
                j["visible"] = g_overlay.visible;
                j["canUndo"] = !g_overlay.undoStack.empty();
                j["canRedo"] = !g_overlay.redoStack.empty();
                return j;
            },
            json());
        if (j.is_null()) { out["error"] = "list: main thread busy (timeout)"; return true; }
        out = std::move(j);
        return true;
    }

    // ---- add: 添加属性线框 ----
    if (!strcmp(op, "add")) {
        ObjectKind kind;
        if (!parseObjectKind(args, kind)) {
            out["error"] = "add: invalid kind (see overlay.kinds)";
            return true;
        }
        bool rect = args.value("rect", false);
        bool inverted = args.value("inverted", false);
        bool open = args.value("open", false);   // (#2855) 非闭合曲线(2锚即有效)
        std::vector<ImVec2> pts;
        if (!parsePoints(args, pts)) {
            out["error"] = "add: points must be [[x,y],...] normalized coords";
            return true;
        }
        // 矩形: 4角点或2对角点(自动补全); 闭合曲线≥3锚点(与手绘一致);
        // 非闭合曲线≥2锚点(#2820口径)
        size_t minPts = rect ? 2 : (open ? 2 : 3);
        if (pts.size() < minPts || pts.size() > kWireframeMaxAnchors) {
            out["error"] = "add: points count must be in [3," +
                           std::to_string(kWireframeMaxAnchors) +
                           "] (rect: 2对角点或4角点; open: 2)";
            return true;
        }
        if (rect && pts.size() == 2) {
            // 2对角点 → 4角(左上/右上/右下/左下)
            ImVec2 a = pts[0], b = pts[1];
            ImVec2 tl{std::min(a.x, b.x), std::min(a.y, b.y)};
            ImVec2 br{std::max(a.x, b.x), std::max(a.y, b.y)};
            pts = {{tl.x, tl.y}, {br.x, tl.y}, {br.x, br.y}, {tl.x, br.y}};
        }
        // 可选线框独立物理参数
        float massMult = 1.f, damping = 160.f, stiffness = 0.66f, springK = 16.f;
        bool physActive = false;
        if (args.contains("physics") && args["physics"].is_object()) {
            const auto& ph = args["physics"];
            physActive = ph.value("active", true);
            massMult = ph.value("massMult", 1.0f);
            damping = ph.value("damping", 160.0f);
            stiffness = ph.value("stiffness", 0.66f);
            springK = ph.value("springK", 16.0f);
        }
        // ⚠值捕获: 超时后任务仍会在主线程稍后执行(mainThreadSync语义),
        // 引用捕获会悬空调用方(HTTP线程)栈帧=0xC0000005(主线程卡顿期
        // overlay/add实测崩溃); pts/vector/标量全部按值拷贝安全。
        bool ok = mainThreadSync<bool>(
            [=] {
                auto& curves = g_overlay.currentCurves();
                if ((int)curves.size() >= 4096) return false;  // 防御: 单图上限
                BezierCurve c = rect ? makeRectCurve(pts)
                                     : makeBezierCurve(pts);
                c.open = open;   // (#2855) 非闭合: 同锚点集, 首尾不闭合
                c.objectKind = kind;
                c.inverted = inverted;
                c.physics.active = physActive;
                c.physics.massMult = massMult;
                c.physics.damping = damping;
                c.physics.stiffness = stiffness;
                c.physics.springK = springK;
                g_overlay.pushUndo();
                curves.push_back(std::move(c));
                g_overlay.save(g_overlay.currentImage);
                g_viewer.needsUpdate = true;
                noteCurvesExternallyModified();
                return true;
            },
            false);
        if (!ok) {
            out["error"] = "add: main thread busy (timeout) or curve limit";
            return true;
        }
        // 新曲线快照(含屏幕坐标) — 主线程二次同步(索引+快照一次读全)
        json added = mainThreadSync<json>(
            [] {
                auto& curves = g_overlay.currentCurves();
                if (curves.empty()) return json();
                return curveChangeJsonMT((int)curves.size() - 1,
                                         curves.back(), true);
            },
            json());
        out["ok"] = true;
        if (!added.is_null()) out["curve"] = std::move(added);
        return true;
    }

    // ---- remove / clear / set_* ----
    if (!strcmp(op, "remove")) {
        int idx = args.value("idx", -1);
        json removed = mainThreadSync<json>(
            [idx] {
                auto& curves = g_overlay.currentCurves();
                if (idx < 0 || idx >= (int)curves.size()) return json();
                json snap = curveChangeJsonMT(idx, curves[idx], false);
                g_overlay.deleteCurve(idx);   // 含pushUndo+save+水面粒子清理
                g_viewer.needsUpdate = true;
                noteCurvesExternallyModified();
                return snap;
            },
            json());
        if (removed.is_null()) {
            out["error"] = "remove: invalid idx or main thread busy";
            return true;
        }
        out["ok"] = true;
        out["removed"] = std::move(removed);
        out["remaining"] = mainThreadSync<int>(
            [] { return (int)g_overlay.currentCurves().size(); }, -1);
        return true;
    }
    if (!strcmp(op, "clear")) {
        bool ok = mainThreadSync<bool>(
            [] {
                if (g_overlay.currentCurves().empty()) return false;
                g_overlay.deleteCurrentCurves();  // 含pushUndo+save+水面清理
                g_viewer.needsUpdate = true;
                noteCurvesExternallyModified();
                return true;
            },
            false);
        if (!ok) { out["ok"] = true; out["note"] = "already empty / main busy"; return true; }
        out["ok"] = true;
        return true;
    }
    // ---- copy: 复制线框到剪贴板(内部+系统, 跨fcc进程) ----
    if (!strcmp(op, "copy")) {
        int idx = args.value("idx", -1);   // idx>=0单条; 缺省=全部
        // 返回 {copied, sys} — copied=内部剪贴板条数, sys=系统剪贴板写入成功
        json r = mainThreadSync<json>(
            [idx] {
                auto& curves = g_overlay.currentCurves();
                if (curves.empty()) return json();
                if (idx >= 0) {
                    if (idx >= (int)curves.size()) return json();
                    g_overlay.clipboard.clear();
                    g_overlay.clipboard.push_back(curves[idx]);
                } else {
                    g_overlay.clipboard = curves;
                }
                bool sys = curvesWriteSystemClipboard(g_overlay.clipboard);
                return json{{"copied", (int)g_overlay.clipboard.size()},
                            {"sys", sys}};
            },
            json());
        if (r.is_null()) {
            out["error"] = "copy: no curves or invalid idx or main thread busy";
            return true;
        }
        out["ok"] = true;
        out["copied"] = r.value("copied", 0);
        out["system_clipboard"] = r.value("sys", false);
        return true;
    }
    // ---- paste: 粘贴剪贴板线框(中心偏移到cx,cy归一化坐标) ----
    if (!strcmp(op, "paste")) {
        float cx = args.value("cx", 0.5f);
        float cy = args.value("cy", 0.5f);
        bool ok = mainThreadSync<bool>(
            [cx, cy] {
                // pasteCurves内部: 系统剪贴板有外部更新线框则先导入(跨进程)
                if (!g_overlay.pasteCurves(ImVec2(cx, cy))) return false;
                g_viewer.needsUpdate = true;
                noteCurvesExternallyModified();
                return true;
            },
            false);
        if (!ok) { out["error"] = "paste: clipboard empty or main thread busy"; return true; }
        out["ok"] = true;
        out["count"] = mainThreadSync<int>(
            [] { return (int)g_overlay.clipboard.size(); }, -1);
        return true;
    }
    if (!strcmp(op, "set_kind")) {
        int idx = args.value("idx", -1);
        ObjectKind kind;
        if (!parseObjectKind(args, kind)) {
            out["error"] = "set_kind: invalid kind (see overlay.kinds)";
            return true;
        }
        json r = mainThreadSync<json>(
            [idx, kind] {
                auto& curves = g_overlay.currentCurves();
                if (idx < 0 || idx >= (int)curves.size()) return json();
                // #10446: 水面→其它属性后无水面线框时, 清除水波粒子
                // (同 deleteCurve — 否则残留slot=无线框水波旧数据)
                const bool wasWater =
                    curves[idx].objectKind == ObjectKind::Water &&
                    curves[idx].anchors.size() >= 3;
                g_overlay.pushUndo();
                curves[idx].objectKind = kind;
                g_overlay.save(g_overlay.currentImage);
                if (wasWater && !hasWaterSurfaceCurves() &&
                    particles::g_particleUI)
                    particles::g_particleUI->clearWaterRippleParticles();
                g_viewer.needsUpdate = true;
                noteCurvesExternallyModified();   // 属性入rebuild hash
                return curveChangeJsonMT(idx, curves[idx], false);
            },
            json());
        if (r.is_null()) { out["error"] = "set_kind: invalid idx or main thread busy"; return true; }
        out["ok"] = true;
        out["curve"] = std::move(r);
        return true;
    }
    if (!strcmp(op, "set_inverted")) {
        int idx = args.value("idx", -1);
        bool inverted = args.value("inverted", true);
        json r = mainThreadSync<json>(
            [idx, inverted] {
                auto& curves = g_overlay.currentCurves();
                if (idx < 0 || idx >= (int)curves.size()) return json();
                g_overlay.pushUndo();
                curves[idx].inverted = inverted;
                g_overlay.save(g_overlay.currentImage);
                g_viewer.needsUpdate = true;
                return curveChangeJsonMT(idx, curves[idx], false);
            },
            json());
        if (r.is_null()) { out["error"] = "set_inverted: invalid idx or main thread busy"; return true; }
        out["ok"] = true;
        out["curve"] = std::move(r);
        return true;
    }
    if (!strcmp(op, "set_points")) {
        int idx = args.value("idx", -1);
        std::vector<ImVec2> pts;
        if (!parsePoints(args, pts) || pts.size() < 3 ||
            pts.size() > kWireframeMaxAnchors) {
            out["error"] = "set_points: points must be [[x,y],...] count [3," +
                           std::to_string(kWireframeMaxAnchors) + "]";
            return true;
        }
        json r = mainThreadSync<json>(
            [idx, pts] {
                auto& curves = g_overlay.currentCurves();
                if (idx < 0 || idx >= (int)curves.size()) return json();
                g_overlay.pushUndo();
                curves[idx].anchors = pts;
                if (curves[idx].isRect)
                    curves[idx].isRect = false;   // 重设锚点后不再是标准矩形
                g_overlay.save(g_overlay.currentImage);
                g_viewer.needsUpdate = true;
                noteCurvesExternallyModified();   // 同数量锚点修改须强制rebuild
                return curveChangeJsonMT(idx, curves[idx], true);
            },
            json());
        if (r.is_null()) { out["error"] = "set_points: invalid idx or main thread busy"; return true; }
        out["ok"] = true;
        out["curve"] = std::move(r);
        return true;
    }
    // ---- sever: 截断线框(#2853) — 控制点处复制一份该点为首尾端点(互不连接):
    //      闭合线框→非闭合曲线(r=1); 非闭合曲线→两段(r=2, 第二段紧随其后
    //      属性继承); 端点/锚点不足拒绝(r=0)。编辑器模式走层=权威直接改层
    //      (保留矢量样式与图层归属), 看图模式走 overlay 快照链(undo/redo)。
    //      与右键菜单"截断线框"/J键同一实现。 ----
    if (!strcmp(op, "sever")) {
        int idx = args.value("idx", -1);
        int anchor = args.value("anchor", -1);
        json r = mainThreadSync<json>(
            [idx, anchor] {
                auto& curves = g_overlay.currentCurves();
                if (idx < 0 || idx >= (int)curves.size()) return json();
                if (g_overlay.activeCurveOverride) {   // 编辑器模式: 层=权威
                    int er = editor::editorSeverCurveAtAnchor(idx, anchor);
                    return json{{"r", er}};
                }
                int vr = g_overlay.severCurveAtAnchor(idx, anchor);
                if (vr == 1 || vr == 2) {
                    g_viewer.needsUpdate = true;
                    noteCurvesExternallyModified();
                }
                return json{{"r", vr}};
            },
            json());
        if (r.is_null()) {
            out["error"] = "sever: invalid idx or main thread busy";
            return true;
        }
        int vr = r.value("r", 0);
        if (vr == 1 || vr == 2) {
            out["ok"] = true;
            out["result"] = vr;   // 1=已截断为非闭合 2=已拆为两段
            out["count"] = mainThreadSync<int>(
                [] { return (int)g_overlay.currentCurves().size(); }, -1);
            // 截断产物快照(闭合→原曲线; 拆分→两段)
            out["curves"] = mainThreadSync<json>(
                [idx] {
                    auto& curves = g_overlay.currentCurves();
                    json arr = json::array();
                    for (int k = idx; k <= idx + 1 && k < (int)curves.size(); k++)
                        arr.push_back(curveChangeJsonMT(k, curves[k], false));
                    return arr;
                },
                json());
            return true;
        }
        out["ok"] = false;
        out["reason"] = vr == 0 ? "endpoint or insufficient anchors" : "no editable curve layer";
        return true;
    }
    // ---- merge: 合并控制点(#2855) — {idx, anchor, target_idx, target_anchor} ----
    //      与拖拽停留1秒同一实现: idx/anchor=拖动源锚点, target_*=吸附目标
    //      (合并点取目标锚点位置)。看图模式: 显式pushUndo(独立单步可撤销,
    //      拒绝时popUndo)→改→save; 编辑器模式走层=权威直接改层(保留矢量
    //      样式与图层归属)+统一历史。返回码: 1=两曲线并一 2=两线框并一
    //      3=自合并 4=自合并退化整条删除 0=拒绝(开闭混合/端点非首尾)
    //      -2=作用域/锁定/删层被拒。 ----
    if (!strcmp(op, "merge")) {
        int idx = args.value("idx", -1);
        int anchor = args.value("anchor", -1);
        int tidx = args.value("target_idx", -1);
        int tanchor = args.value("target_anchor", -1);
        json r = mainThreadSync<json>(
            [idx, anchor, tidx, tanchor] {
                auto& curves = g_overlay.currentCurves();
                if (idx < 0 || idx >= (int)curves.size() || tidx < 0 ||
                    tidx >= (int)curves.size())
                    return json();
                if (g_overlay.activeCurveOverride) {   // 编辑器模式: 层=权威
                    int er = editor::editorMergeControlPoints(idx, anchor, tidx,
                                                              tanchor);
                    if (er == 1 || er == 2 || er == 3 || er == 4)
                        g_viewer.needsUpdate = true;
                    return json{{"r", er}};
                }
                g_overlay.pushUndo();   // RPC离散入口: 独立单步撤销
                int vr = g_overlay.mergeControlPoints(idx, anchor, tidx, tanchor);
                if (vr > 0) {
                    g_viewer.needsUpdate = true;
                    noteCurvesExternallyModified();
                } else {
                    g_overlay.popUndo();   // 拒绝: 弹出无用快照
                }
                return json{{"r", vr}};
            },
            json());
        if (r.is_null()) {
            out["error"] = "merge: invalid idx or main thread busy";
            return true;
        }
        int vr = r.value("r", 0);
        if (vr == 1 || vr == 2 || vr == 3 || vr == 4) {
            out["ok"] = true;
            out["result"] = vr;
            out["count"] = mainThreadSync<int>(
                [] { return (int)g_overlay.currentCurves().size(); }, -1);
            // 合并产物快照(源槽位起两条: 主结果+可能的第二段)
            out["curves"] = mainThreadSync<json>(
                [idx] {
                    auto& curves = g_overlay.currentCurves();
                    json arr = json::array();
                    for (int k = idx; k <= idx + 1 && k < (int)curves.size(); k++)
                        arr.push_back(curveChangeJsonMT(k, curves[k], false));
                    return arr;
                },
                json());
            return true;
        }
        out["ok"] = false;
        out["reason"] = vr == -2 ? "layer locked or out of scope"
                                 : "rejected (mixed open/closed or non-endpoint)";
        return true;
    }
    // ---- autofit: 自动匹配轮廓(纯GPU N点并发魔术棒) — 脚本/测试入口 ----
    // 与右键菜单"自动匹配轮廓"同一算法(curveAutoFitContour), 参数可选覆盖;
    // 成功: 新锚点写回+undo+持久化; 失败: 曲线不变(error字段说明原因)。
    if (!strcmp(op, "autofit")) {
        int idx = args.value("idx", -1);
        ContourFitParams prm; // 默认参数(同UI窗口), 可选覆盖
        prm.tolerance = args.value("tolerance", prm.tolerance);
        prm.feather = args.value("feather", prm.feather);
        prm.precision = args.value("precision", prm.precision);
        prm.mode = args.value("mode", 1); // 1=外扩 0=收缩
        prm.hueWeight = args.value("hueWeight", prm.hueWeight);
        prm.satWeight = args.value("satWeight", prm.satWeight);
        prm.valWeight = args.value("valWeight", prm.valWeight);
        struct Snap {
            bool ok = false;
            bool editor = false;
            std::string src;
            BezierCurve c;
        };
        Snap snap = mainThreadSync<Snap>(
            [idx] {
                Snap s;
                auto& curves = g_overlay.currentCurves();
                if (idx < 0 || idx >= (int)curves.size()) return s;
                s.ok = true;
                s.c = curves[idx];
                s.editor = editor::isEditorActive();
                s.src = g_overlay.currentImage;
                return s;
            },
            Snap());
        if (!snap.ok) {
            out["error"] = "autofit: invalid idx or main thread busy";
            return true;
        }
        // #2272 语义识别: 默认按曲线物体属性自动启用(天空/水面/树林/草地/
        // 人脸); JSON "semantic" 显式覆盖(0=关闭, 或ObjectKind值1/2/6/7/8)
        prm.semantic = args.contains("semantic")
                           ? args.value("semantic", 0)
                           : objectKindSemanticClass(snap.c.objectKind);
        // 像素获取: 编辑器=主线程合成画布; 看图=像素缓存(必要时同步解码)
        std::vector<uint8_t> pix;
        int pw = 0, ph = 0;
        if (snap.editor) {
            pix = mainThreadSync<std::vector<uint8_t>>(
                [] {
                    auto& ectx = editor::editorCtx();
                    if (ectx.canvasW <= 8 || ectx.canvasH <= 8 ||
                        ectx.layers.empty())
                        return std::vector<uint8_t>();
                    std::vector<uint8_t> p((size_t)ectx.canvasW *
                                           ectx.canvasH * 4);
                    editor::compositeLayers(ectx.layers, ectx.canvasW,
                                            ectx.canvasH, p.data());
                    return p;
                },
                std::vector<uint8_t>());
            if (!pix.empty()) {
                auto& ectx = editor::editorCtx();
                pw = ectx.canvasW;
                ph = ectx.canvasH;
            }
        } else {
            PixelData pd;
            {
                std::lock_guard<std::mutex> lk(g_pixelMutex);
                auto it = g_pixelCache.find(snap.src);
                if (it != g_pixelCache.end() && it->second.pixels &&
                    it->second.w > 8 && it->second.h > 8)
                    pd = it->second;
            }
            if (!pd.pixels || pd.w <= 8 || pd.h <= 8) {
                pd = decodeFileDownsampled(snap.src, g_maxTextureSize);
            }
            if (pd.pixels && pd.w > 8 && pd.h > 8) {
                pix.assign(pd.pixels->begin(), pd.pixels->end());
                pw = pd.w;
                ph = pd.h;
            }
        }
        if (pw <= 8) {
            out["error"] = "autofit: pixels unavailable";
            return true;
        }
        // GPU拟合(本线程; contourGpu专用D3D11设备, 不占渲染线程)
        BezierCurve fitted;
        float ratio = 0;
        bool ok = curveAutoFitContour(snap.c, fitted, pix.data(), pw, ph, prm,
                                      &ratio);
        if (!ok) {
            out["error"] = "autofit: contour match failed (adjust tolerance/mode)";
            return true;
        }
        // 主线程写回 + undo + 持久化 (fitted值捕获: 超时后主线程仍执行)
        json r = mainThreadSync<json>(
            [idx, fitted, ratio] {
                auto& curves = g_overlay.currentCurves();
                if (idx < 0 || idx >= (int)curves.size()) return json();
                g_overlay.pushUndo();
                curves[idx] = fitted;
                g_overlay.save(g_overlay.currentImage);
                g_viewer.needsUpdate = true;
                noteCurvesExternallyModified();
                return curveChangeJsonMT(idx, curves[idx], true);
            },
            json());
        if (r.is_null()) {
            out["error"] = "autofit: main thread busy on writeback";
            return true;
        }
        out["ok"] = true;
        out["snap_ratio"] = ratio;
        out["anchors"] = (int)fitted.anchors.size();
        out["curve"] = std::move(r);
        return true;
    }
    // ---- autofit_window: 自动匹配轮廓调节窗口程序化打开 (脚本/测试入口) ----
    // {idx} → 主线程 openAutoFitContourWindow(像素快照+默认参数+首次自动
    // 拟合, 属性线框自动启用语义识别); 打开失败(索引无效/像素不可用)报错。
    if (!strcmp(op, "autofit_window")) {
        int idx = args.value("idx", -1);
        bool opened = mainThreadSync<bool>(
            [idx] { return openAutoFitContourWindow(idx) == 1; }, false);
        if (!opened) {
            out["error"] =
                "autofit_window: open failed (invalid idx or pixels "
                "unavailable)";
            return true;
        }
        out["ok"] = true;
        return true;
    }
    // ---- curve_physics: "线框设置"窗口程序化打开/关闭 (F8 #3071 测试入口) ----
    // 正常交互路径=鼠标悬停控制点+E键/右键菜单(依赖OS光标hover, 自动化注入
    // 只改ImGui io满足不了); {idx}打开 / {close:true}关闭, 返回当前开窗索引。
    if (!strcmp(op, "curve_physics")) {
        bool close = args.value("close", false);
        int idx = args.value("idx", -1);
        int r = mainThreadSync<int>([close, idx] {
            if (close)
                closeCurvePhysicsParams();
            else if (idx >= 0)
                openCurvePhysicsParams(idx);
            return isCurvePhysicsOpen() ? curvePhysicsCurveIdx() : -1;
        }, -2);
        if (r == -2) {
            out["error"] = "curve_physics: main thread busy";
            return true;
        }
        out["ok"] = true;
        out["idx"] = r;
        return true;
    }
    // ---- autofit_set: 调节窗口参数写入 (#2272 RPC, 与拖滑条同路径refit) ----
    // {tolerance?, feather?, precision?, mode?, semantic?} → 修改窗口当前
    // 参数并经防抖触发后台重拟合(等价真人拖滑块); 窗口未开返回错误。
    if (!strcmp(op, "autofit_set")) {
        AutoFitParamsOverride o;
        if (args.contains("tolerance"))
            { o.tolerance = args.value("tolerance", 0.0f); o.has |= 0x1; }
        if (args.contains("feather"))
            { o.feather = args.value("feather", 0.0f); o.has |= 0x2; }
        if (args.contains("precision"))
            { o.precision = args.value("precision", 0.0f); o.has |= 0x4; }
        if (args.contains("mode"))
            { o.mode = args.value("mode", 1); o.has |= 0x8; }
        if (args.contains("semantic"))
            { o.semantic = args.value("semantic", 1); o.has |= 0x10; }
        if (!o.has) {
            out["error"] = "autofit_set: no fields given";
            return true;
        }
        int ok = mainThreadSync<int>([o] { return setAutoFitParams(o); }, 0);
        if (!ok) {
            out["error"] = "autofit_set: window not open (autofit_window first)";
            return true;
        }
        out["ok"] = true;
        return true;
    }
    // ---- autofit_state: 调节窗口当前参数+拟合状态读回 (#2272 RPC) ----
    if (!strcmp(op, "autofit_state")) {
        AutoFitStateSnapshot s = getAutoFitState();
        out["valid"] = s.valid;
        out["curve_idx"] = s.curveIdx;
        out["tolerance"] = s.tolerance;
        out["feather"] = s.feather;
        out["precision"] = s.precision;
        out["mode"] = s.mode;
        out["semantic"] = s.semantic;
        out["busy"] = s.busy;
        out["last_fit_ok"] = s.lastFitOk;
        out["snap_ratio"] = s.snapRatio;
        out["anchors"] = s.anchors;
        return true;
    }
    // ---- set_physics: 物理参数(质量/阻尼/...) ----
    if (!strcmp(op, "set_physics")) {
        int idx = args.value("idx", -1);
        // 只覆盖给出的字段, 其余保持原值
        bool hasActive = args.contains("active");
        bool active = args.value("active", true);
        bool hasMass = args.contains("massMult");
        float massMult = args.value("massMult", 1.0f);
        bool hasDamp = args.contains("damping");
        float damping = args.value("damping", 160.0f);
        bool hasStiff = args.contains("stiffness");
        float stiffness = args.value("stiffness", 0.66f);
        bool hasSpring = args.contains("springK");
        float springK = args.value("springK", 16.0f);
        json r = mainThreadSync<json>(
            [=] {
                auto& curves = g_overlay.currentCurves();
                if (idx < 0 || idx >= (int)curves.size()) return json();
                g_overlay.pushUndo();
                auto& ph = curves[idx].physics;
                if (hasActive) ph.active = active;
                if (hasMass) ph.massMult = massMult;
                if (hasDamp) ph.damping = damping;
                if (hasStiff) ph.stiffness = stiffness;
                if (hasSpring) ph.springK = springK;
                g_overlay.save(g_overlay.currentImage);
                g_viewer.needsUpdate = true;
                noteCurvesExternallyModified();   // 物理参数入rebuild hash
                return curveChangeJsonMT(idx, curves[idx], false);
            },
            json());
        if (r.is_null()) { out["error"] = "set_physics: invalid idx or main thread busy"; return true; }
        out["ok"] = true;
        out["curve"] = std::move(r);
        return true;
    }

    // ---- undo / redo: 线框历史(与编辑器历史独立) ----
    if (!strcmp(op, "undo") || !strcmp(op, "redo")) {
        bool isUndo = (op[0] == 'u');
        json r = mainThreadSync<json>(
            [isUndo] {
                bool ok = isUndo ? g_overlay.undo() : g_overlay.redo();
                if (ok) {
                    noteCurvesExternallyModified();
                    g_viewer.needsUpdate = true;
                }
                return json{{"ok", ok},
                            {"count", (int)g_overlay.currentCurves().size()}};
            },
            json());
        if (r.is_null()) { out["error"] = "undo/redo: main thread busy"; return true; }
        out = std::move(r);
        if (!out["ok"].get<bool>()) out["error"] = std::string(op) + ": nothing to do";
        return true;
    }

    out["error"] = std::string("overlay: unknown op '") + op + "'";
    return true;
}

// ============================================================================
// physics 域 — 本图物理参数(per-image PhysicsParams)读写 + 全局默认
// 覆盖"物理参数窗口/声浪面板/图片设置面板"全部参数(面板全API化)。
//   get    — 当前图有效参数(含active标志; 无覆盖时返回全局默认)
//   set    — {字段:值,...} 更新本图覆盖(自动active=true)并应用+持久化
//   reset  — 清除本图覆盖, 恢复全局默认
//   global — 读/写全局默认(systemPhysics): 无参数=读, {field:value}=写
// 字段名与 PhysicsParams 对应: sbMass/sbDamping/sbStiffness/sbSpringK/
//   sbDomeHeight/sbScale/sbIterations/sbCollisionIterations/sbInitialImpulse/
//   sbPokeStrength/sbDragInfluence/sbNestingMassMult/sbMaxStretch/
//   sbClothMeshDivisions/sbClothMass/sbClothDamping/sbClothSpringK/
//   sbClothStiffness/sbClothDragInfluence/sbClothInitialImpulse/sbClothMaxStretch/
//   wind*(8字段)/airwave*(10字段)/shadow/bgmPath/bgmVolume/hidden/topmost
// ============================================================================
static json physicsParamsToJson(const PhysicsParams& p) {
    json j;
    j["active"] = p.active;
    j["sb"] = {
        {"scale", p.sbScale}, {"mass", p.sbMass}, {"damping", p.sbDamping},
        {"stiffness", p.sbStiffness}, {"springK", p.sbSpringK},
        {"domeHeight", p.sbDomeHeight}, {"initialImpulse", p.sbInitialImpulse},
        {"pokeStrength", p.sbPokeStrength}, {"dragInfluence", p.sbDragInfluence},
        {"nestingMassMult", p.sbNestingMassMult}, {"maxStretch", p.sbMaxStretch},
        {"iterations", p.sbIterations},
        {"collisionIterations", p.sbCollisionIterations}};
    j["cloth"] = {
        {"meshDivisions", p.sbClothMeshDivisions}, {"mass", p.sbClothMass},
        {"damping", p.sbClothDamping}, {"springK", p.sbClothSpringK},
        {"stiffness", p.sbClothStiffness},
        {"dragInfluence", p.sbClothDragInfluence},
        {"initialImpulse", p.sbClothInitialImpulse},
        {"maxStretch", p.sbClothMaxStretch}};
    j["wind"] = {
        {"intervalMin", p.windIntervalMin}, {"intervalMax", p.windIntervalMax},
        {"forceMin", p.windForceMin}, {"forceMax", p.windForceMax},
        {"duration", p.windDuration}, {"direction", p.windDirection},
        {"wavelength", p.windWavelength}, {"frequency", p.windFrequency},
        {"constant", p.windConstant}, {"strength", p.windStrength},
        {"turbulence", p.windTurbulence}};
    j["airwave"] = {
        {"active", p.airwaveActive}, {"volume", p.airwaveVolume},
        {"duration", p.airwaveDuration}, {"wavelength", p.airwaveWavelength},
        {"frequency", p.airwaveFrequency}, {"beatMult", p.airwaveBeatMult},
        {"bassMult", p.airwaveBassMult}, {"idleMult", p.airwaveIdleMult},
        {"direction", p.airwaveDirection},
        {"aeroDirection", p.airwaveAeroDirection},
        {"soundField", p.airwaveSoundField}};
    j["settings"] = {
        {"active", p.settingsActive}, {"shadow", p.shadow},
        {"bgmPath", p.bgmPath}, {"bgmVolume", p.bgmVolume},
        {"hidden", p.hidden}, {"topmost", p.topmost},
        {"swActive", p.swActive}, {"swCloth", p.swCloth},
        {"swSb", p.swSb}, {"swAirwave", p.swAirwave},
        {"swSoundField", p.swSoundField}};
    return j;
}

// 字段写入(数值型): 返回写入数
static int physicsApplyFields(PhysicsParams& p, const json& args) {
    int n = 0;
    auto f = [&](const char* k, float& dst) {
        if (args.contains(k) && args[k].is_number()) {
            dst = args[k].get<float>();
            n++;
        }
    };
    auto i = [&](const char* k, int& dst) {
        if (args.contains(k) && args[k].is_number_integer()) {
            dst = args[k].get<int>();
            n++;
        }
    };
    auto b = [&](const char* k, bool& dst) {
        if (args.contains(k) && args[k].is_boolean()) {
            dst = args[k].get<bool>();
            n++;
        }
    };
    auto s = [&](const char* k, std::string& dst) {
        if (args.contains(k) && args[k].is_string()) {
            dst = args[k].get<std::string>();
            n++;
        }
    };
    f("scale", p.sbScale); f("mass", p.sbMass); f("damping", p.sbDamping);
    f("stiffness", p.sbStiffness); f("springK", p.sbSpringK);
    f("domeHeight", p.sbDomeHeight); f("initialImpulse", p.sbInitialImpulse);
    f("pokeStrength", p.sbPokeStrength); f("dragInfluence", p.sbDragInfluence);
    f("nestingMassMult", p.sbNestingMassMult); f("maxStretch", p.sbMaxStretch);
    i("iterations", p.sbIterations); i("collisionIterations", p.sbCollisionIterations);
    i("clothMeshDivisions", p.sbClothMeshDivisions); f("clothMass", p.sbClothMass);
    f("clothDamping", p.sbClothDamping); f("clothSpringK", p.sbClothSpringK);
    f("clothStiffness", p.sbClothStiffness);
    f("clothDragInfluence", p.sbClothDragInfluence);
    f("clothInitialImpulse", p.sbClothInitialImpulse);
    f("clothMaxStretch", p.sbClothMaxStretch);
    f("windIntervalMin", p.windIntervalMin); f("windIntervalMax", p.windIntervalMax);
    f("windForceMin", p.windForceMin); f("windForceMax", p.windForceMax);
    f("windDuration", p.windDuration); f("windDirection", p.windDirection);
    f("windWavelength", p.windWavelength); f("windFrequency", p.windFrequency);
    f("windConstant", p.windConstant); f("windStrength", p.windStrength);
    f("windTurbulence", p.windTurbulence);
    b("airwaveActive", p.airwaveActive); f("airwaveVolume", p.airwaveVolume);
    f("airwaveDuration", p.airwaveDuration); f("airwaveWavelength", p.airwaveWavelength);
    f("airwaveFrequency", p.airwaveFrequency); f("airwaveBeatMult", p.airwaveBeatMult);
    f("airwaveBassMult", p.airwaveBassMult); f("airwaveIdleMult", p.airwaveIdleMult);
    f("airwaveDirection", p.airwaveDirection);
    f("airwaveAeroDirection", p.airwaveAeroDirection);
    b("airwaveSoundField", p.airwaveSoundField);
    b("settingsActive", p.settingsActive); b("shadow", p.shadow);
    s("bgmPath", p.bgmPath); i("bgmVolume", p.bgmVolume);
    b("hidden", p.hidden); b("topmost", p.topmost);
    b("swActive", p.swActive); b("swCloth", p.swCloth);
    b("swSb", p.swSb); b("swAirwave", p.swAirwave);
    b("swSoundField", p.swSoundField);
    return n;
}

bool rpcPhysics(const char* op, const json& args, json& out) {
    // ---- get: 当前图有效参数 ----
    if (!strcmp(op, "get")) {
        json j = mainThreadSync<json>(
            [] {
                json j;
                j["image"] = g_overlay.currentImage;
                auto it = g_overlay.imagePhysics.find(g_overlay.currentImage);
                if (it != g_overlay.imagePhysics.end()) {
                    j["override"] = physicsParamsToJson(it->second);
                    j["hasOverride"] = it->second.active ||
                                       it->second.airwaveActive ||
                                       it->second.settingsActive ||
                                       it->second.swActive;
                } else {
                    j["hasOverride"] = false;
                }
                j["effective"] = physicsParamsToJson(getGlobalPhysicsDefaults());
                return j;
            },
            json());
        if (j.is_null()) { out["error"] = "physics.get: main thread busy"; return true; }
        out = std::move(j);
        return true;
    }
    // ---- set: 本图覆盖(应用+持久化) ----
    if (!strcmp(op, "set")) {
        bool physics = args.value("physics", true);   // 物理覆盖active标志
        // 值捕获args: 超时后主线程仍执行(同add悬空防御)
        json r = mainThreadSync<json>(
            [args, physics] {
                PhysicsParams& p = g_overlay.imagePhysics[g_overlay.currentImage];
                int n = physicsApplyFields(p, args);
                if (n == 0) return json{{"error", "physics.set: no valid fields"}};
                // 物理字段存在 → 激活物理覆盖; 声浪/设置字段独立标志
                bool hasPhys = args.contains("mass") || args.contains("damping") ||
                               args.contains("stiffness") || args.contains("springK") ||
                               args.contains("scale") || args.contains("iterations") ||
                               args.contains("domeHeight") ||
                               args.contains("collisionIterations") ||
                               args.contains("initialImpulse") ||
                               args.contains("pokeStrength") ||
                               args.contains("dragInfluence") ||
                               args.contains("nestingMassMult") ||
                               args.contains("maxStretch") ||
                               args.contains("clothMass") ||
                               args.contains("clothDamping");
                bool hasAirwave = args.contains("airwaveVolume") ||
                                  args.contains("airwaveDuration") ||
                                  args.contains("airwaveBeatMult") ||
                                  args.contains("airwaveBassMult") ||
                                  args.contains("airwaveIdleMult");
                if (physics && hasPhys) p.active = true;
                if (hasAirwave) p.airwaveActive = true;
                if (args.contains("shadow") || args.contains("bgmPath") ||
                    args.contains("hidden") || args.contains("topmost"))
                    p.settingsActive = true;
                // 效果开关字段 → 激活swActive覆盖 (#10838)
                if (args.contains("swCloth") || args.contains("swSb") ||
                    args.contains("swAirwave") || args.contains("swSoundField"))
                    p.swActive = true;
                p.applyToConfig(g_config);   // 应用到运行时(同物理参数窗口路径)
                if (p.swActive) p.applySwitchesToConfig(g_config); // 效果开关
                g_viewer.needsUpdate = true;
                g_overlay.save(g_overlay.currentImage);   // 持久化
                return json{{"ok", true},
                            {"set", n},
                            {"params", physicsParamsToJson(p)}};
            },
            json());
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
    }
    // ---- reset: 清除本图覆盖 ----
    if (!strcmp(op, "reset")) {
        json r = mainThreadSync<json>(
            [] {
                auto it = g_overlay.imagePhysics.find(g_overlay.currentImage);
                if (it == g_overlay.imagePhysics.end())
                    return json{{"ok", true}, {"note", "no override"}};
                g_overlay.imagePhysics.erase(it);
                applySystemPhysicsToRuntime();   // 恢复全局默认到运行时
                g_viewer.needsUpdate = true;
                g_overlay.save(g_overlay.currentImage);
                return json{{"ok", true}, {"reset", true}};
            },
            json());
        if (r.is_null()) { out["error"] = "physics.reset: main thread busy"; return true; }
        out = std::move(r);
        return true;
    }
    // ---- global: 全局默认参数读/写 ----
    if (!strcmp(op, "global")) {
        // 值捕获args: 超时后主线程仍执行(同add悬空防御)
        json r = mainThreadSync<json>(
            [args] {
                PhysicsParams& sys = systemPhysics();
                if (args.empty() || !args.is_object() || args.size() == 0)
                    return json{{"ok", true},
                                {"params", physicsParamsToJson(sys)}};
                int n = physicsApplyFields(sys, args);
                if (n == 0)
                    return json{{"error", "physics.global: no valid fields"}};
                applySystemPhysicsToRuntime();
                updateGlobalPhysicsDefaults();
                g_viewer.needsUpdate = true;
                settingsSave();
                return json{{"ok", true},
                            {"set", n},
                            {"params", physicsParamsToJson(sys)}};
            },
            json());
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
    }
    out["error"] = std::string("physics: unknown op '") + op + "'";
    return true;
}

} // namespace fccrpc
