// ============================================================================
// overlay_rpc.cpp — #1826 属性线框 RPC 域 (fccRpcDispatch 第二部分)
//
// 需求: debug-server/lua 远程添加各种属性线框、修改各种参数(通过lua)。
// 坐标语义: 图像归一化坐标 [0,1]² (与 BezierCurve.anchors 一致; 左上原点,
//           x右y下; 与旋转无关 — 旋转是显示期变换, 存储坐标始终图像空间)。
//
// op 一览:
//   kinds        — ObjectKind 属性枚举表(ground/water/sky/prop/cloth/
//                  ornament/face/forest/grass, 含中文与英文名)
//   list         — 当前图片全部线框(kind/inverted/isRect/anchors/physics)
//   add          — {kind, points:[[x,y]...], rect?, inverted?, physics?}
//                  rect=true: points=4角点 → makeRectCurve(直角贝塞尔16锚);
//                  否则 points≥3 → makeBezierCurve(闭合曲线锚点环)
//   remove       — {idx}                    删除指定线框
//   clear        — {}                        清空当前图片全部线框
//   set_kind     — {idx, kind}               修改物体属性(地面/水面/天空...)
//   set_inverted — {idx, inverted}           反相(挖孔)开关
//   set_points   — {idx, points}             重设锚点集
//   set_physics  — {idx, active?, massMult?, damping?, stiffness?, springK?}
//                                            线框独立物理参数
//
// 线程: 任意线程入口 → fcc::mainThreadSync 主线程执行(g_overlay 非线程安全;
// 与 fbx_rpc.cpp 同款模式, 主循环卡顿时超时报错不挂死HTTP连接)。
// 修改后调用 noteCurvesExternallyModified() 强制下帧布料 rebuild(数量/
// 属性hash检测覆盖不到"同数量锚点修改"的场景) — 与手绘拖拽0.3s后rebuild
// 行为对齐, 无感知延迟差异。
// ============================================================================
#include "fcc_rpc.h"
#include "curve.h"
#include "viewer.h"
#include "softbody_render.h"
#include "main_dispatch.h"
#include "log.h"

#include <nlohmann/json.hpp>
#include <cmath>
#include <cctype>
#include <cstring>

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
            return false;
        }
    }
    outKind = kDefaultObjectKind;   // 缺省=布料(与手绘默认一致)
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
                    arr.push_back(curveToJson((int)i, curves[i]));
                j["curves"] = std::move(arr);
                j["count"] = (int)curves.size();
                j["visible"] = g_overlay.visible;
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
        std::vector<ImVec2> pts;
        if (!parsePoints(args, pts)) {
            out["error"] = "add: points must be [[x,y],...] normalized coords";
            return true;
        }
        // 矩形4角点; 闭合曲线≥3锚点(与手绘一致); 上限同 kWireframeMaxAnchors
        size_t minPts = rect ? 3 : 3;   // rect传4角最常见, ≥3角多边形也支持
        if (pts.size() < minPts || pts.size() > kWireframeMaxAnchors) {
            out["error"] = "add: points count must be in [3," +
                           std::to_string(kWireframeMaxAnchors) + "]";
            return true;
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
        bool ok = mainThreadSync<bool>(
            [&] {
                auto& curves = g_overlay.currentCurves();
                if ((int)curves.size() >= 4096) return false;  // 防御: 单图上限
                BezierCurve c = rect ? makeRectCurve(pts)
                                     : makeBezierCurve(pts);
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
        out["ok"] = true;
        out["idx"] = mainThreadSync<int>(
            [] { return (int)g_overlay.currentCurves().size() - 1; }, -1);
        return true;
    }

    // ---- remove / clear / set_* ----
    if (!strcmp(op, "remove")) {
        int idx = args.value("idx", -1);
        bool ok = mainThreadSync<bool>(
            [idx] {
                auto& curves = g_overlay.currentCurves();
                if (idx < 0 || idx >= (int)curves.size()) return false;
                g_overlay.deleteCurve(idx);   // 含pushUndo+save+水面粒子清理
                g_viewer.needsUpdate = true;
                noteCurvesExternallyModified();
                return true;
            },
            false);
        if (!ok) { out["error"] = "remove: invalid idx or main thread busy"; return true; }
        out["ok"] = true;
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
    if (!strcmp(op, "set_kind")) {
        int idx = args.value("idx", -1);
        ObjectKind kind;
        if (!parseObjectKind(args, kind)) {
            out["error"] = "set_kind: invalid kind (see overlay.kinds)";
            return true;
        }
        bool ok = mainThreadSync<bool>(
            [idx, kind] {
                auto& curves = g_overlay.currentCurves();
                if (idx < 0 || idx >= (int)curves.size()) return false;
                g_overlay.pushUndo();
                curves[idx].objectKind = kind;
                g_overlay.save(g_overlay.currentImage);
                g_viewer.needsUpdate = true;
                noteCurvesExternallyModified();   // 属性入rebuild hash
                return true;
            },
            false);
        if (!ok) { out["error"] = "set_kind: invalid idx or main thread busy"; return true; }
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "set_inverted")) {
        int idx = args.value("idx", -1);
        bool inverted = args.value("inverted", true);
        bool ok = mainThreadSync<bool>(
            [idx, inverted] {
                auto& curves = g_overlay.currentCurves();
                if (idx < 0 || idx >= (int)curves.size()) return false;
                g_overlay.pushUndo();
                curves[idx].inverted = inverted;
                g_overlay.save(g_overlay.currentImage);
                g_viewer.needsUpdate = true;
                return true;
            },
            false);
        if (!ok) { out["error"] = "set_inverted: invalid idx or main thread busy"; return true; }
        out["ok"] = true;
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
        bool ok = mainThreadSync<bool>(
            [idx, pts] {
                auto& curves = g_overlay.currentCurves();
                if (idx < 0 || idx >= (int)curves.size()) return false;
                g_overlay.pushUndo();
                curves[idx].anchors = pts;
                if (curves[idx].isRect)
                    curves[idx].isRect = false;   // 重设锚点后不再是标准矩形
                g_overlay.save(g_overlay.currentImage);
                g_viewer.needsUpdate = true;
                noteCurvesExternallyModified();   // 同数量锚点修改须强制rebuild
                return true;
            },
            false);
        if (!ok) { out["error"] = "set_points: invalid idx or main thread busy"; return true; }
        out["ok"] = true;
        return true;
    }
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
        bool ok = mainThreadSync<bool>(
            [=] {
                auto& curves = g_overlay.currentCurves();
                if (idx < 0 || idx >= (int)curves.size()) return false;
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
                return true;
            },
            false);
        if (!ok) { out["error"] = "set_physics: invalid idx or main thread busy"; return true; }
        out["ok"] = true;
        return true;
    }

    out["error"] = std::string("overlay: unknown op '") + op + "'";
    return true;
}

} // namespace fccrpc
