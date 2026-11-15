// ============================================================================
// engine/ui_node.cpp — UiNode 基类与基础控件实现 (refine-plan P1)
//
// 设计原则: 每个控件 = 属性声明 + onDraw 里一个 ImGui 调用(~60 行);
// 值变更走 "changed" 信号({key,value,old} 同 Object::set 契约);
// label 为 i18n key, 渲染时经 uiTr 翻译(默认恒等, 集成时绑定 _()).
// ============================================================================
#include "ui_node.h"

#include <cstring>

#include "class_db.h"
#include "i18n.h"
#include "panel_snap.h"

namespace engine {

// ---- i18n 绑定 ----
static I18nFn s_i18n = nullptr;
void uiSetI18n(I18nFn fn) { s_i18n = fn; }
const char* uiTr(const char* key) {
    if (s_i18n) return s_i18n(key);
    return key;                                 // 未绑定=恒等(单测/工具)
}

// ---- UiNode ----

UiNode::UiNode() {
    defProperty(
        "x", PropMeta{"x", "pos x", 0, 0, false, true, false},
        [this](Json& o) { o = x_; return true; },
        [this](const Json& v) { x_ = v.get<float>(); return true; });
    defProperty(
        "y", PropMeta{"y", "pos y", 0, 0, false, true, false},
        [this](Json& o) { o = y_; return true; },
        [this](const Json& v) { y_ = v.get<float>(); return true; });
    defProperty(
        "w", PropMeta{"w", "width", 0, 0, false, true, false},
        [this](Json& o) { o = w_; return true; },
        [this](const Json& v) { w_ = v.get<float>(); return true; });
    defProperty(
        "h", PropMeta{"h", "height", 0, 0, false, true, false},
        [this](Json& o) { o = h_; return true; },
        [this](const Json& v) { h_ = v.get<float>(); return true; });
    defProperty(
        "visible", PropMeta{"visible", "draw or not", 0, 0, false, true, false},
        [this](Json& o) { o = selfVisible_; return true; },
        [this](const Json& v) { selfVisible_ = v.get<bool>(); return true; });
    defProperty(
        "enabled", PropMeta{"enabled", "interactive or not", 0, 0, false, true, false},
        [this](Json& o) { o = enabled_; return true; },
        [this](const Json& v) { enabled_ = v.get<bool>(); return true; });
}

std::string UiNode::labelId() const {
    // §6 ID 稳定性: 显示部分=翻译后 label, ID 部分=对象 id(会话稳定)
    std::string disp = label.empty() ? name : label;
    return disp + "###" + std::to_string(id());
}

void UiNode::drawTree(UiContext& ctx) {
    if (!selfVisible_) return;
    // 只调 onDraw: 子树遍历责任在容器控件(UiWindow/UiCollapsing/未来布局
    // 节)的 onDraw 内 —— 各容器决定子项上下文(Begin/Collapsing 内/排版)
    onDraw(ctx);
}

// ---- UiWindow ----

UiWindow::UiWindow() {
    defSignal("closed");
    defProperty(
        "open", PropMeta{"open", "window open", 0, 0, false, true, false},
        [this](Json& o) { o = open_; return true; },
        [this](const Json& v) {
            bool nv = v.get<bool>();
            if (open_ && !nv) emit("closed", Json{{"path", path()}});
            open_ = nv;
            return true;
        });
    defProperty(
        "snapEnabled", PropMeta{"snapEnabled", "panel snap", 0, 0, false, true, false},
        [this](Json& o) { o = snapEnabled_; return true; },
        [this](const Json& v) { snapEnabled_ = v.get<bool>(); return true; });
}

void UiWindow::onDraw(UiContext&) {
    if (!open_) return;
    const std::string id = labelId();
    if (snapEnabled_) {
        // persistKey 必须指向稳定存储: psnap::frame 首帧把 cfg.name 存入
        // s.persistKey 跨帧使用(吸附边持久化), 栈上 c_str() = UAF
        snapKeyBuf_ = "eng." + path();
        snapCfg_.name = snapKeyBuf_.c_str();
        psnap::frame(snap_, snapCfg_);
    }
    if (!ImGui::Begin(id.c_str(), &open_, winFlags_)) {
        // 折叠的 window(Begin false)仍需 End; 子项跳过(ImGui 折叠语义)
        if (snapEnabled_) psnap::end(snap_);
        ImGui::End();
        if (!open_) emit("closed", Json{{"path", path()}});
        return;
    }
    UiContext ctx{&ImGui::GetIO(), ImGui::GetIO().DeltaTime};
    for (Node* c : children()) {
        if (UiNode* u = c->asUiNode()) u->drawTree(ctx);
    }
    if (snapEnabled_) psnap::end(snap_);
    ImGui::End();
    if (!open_) emit("closed", Json{{"path", path()}});
}

// ---- UiLabel ----

UiLabel::UiLabel() {
    defProperty(
        "text", PropMeta{"text", "label text", 0, 0, false, true, false},
        [this](Json& o) { o = text; return true; },
        [this](const Json& v) { text = v.get<std::string>(); return true; });
}

void UiLabel::onDraw(UiContext&) {
    ImGui::TextUnformatted(uiTr(text.c_str()));
}

// ---- UiButton ----

UiButton::UiButton() {
    defSignal("clicked");
}

void UiButton::onDraw(UiContext&) {
    if (!enabled_) { ImGui::BeginDisabled(); }
    if (ImGui::Button(uiTr(label.empty() ? name.c_str() : label.c_str()))) {
        emit("clicked", Json{{"path", path()}});
        markDirty();
    }
    if (!enabled_) { ImGui::EndDisabled(); }
}

// ---- UiCheckbox ----

UiCheckbox::UiCheckbox() {
    defProperty(
        "value", PropMeta{"value", "checked", 0, 0, false, true, false},
        [this](Json& o) { o = pBool_ ? *pBool_ : value; return true; },
        [this](const Json& v) {
            bool nv = v.get<bool>();
            if (pBool_) *pBool_ = nv;
            else value = nv;
            return true;
        });
}

void UiCheckbox::onDraw(UiContext&) {
    if (!enabled_) ImGui::BeginDisabled();
    bool v = pBool_ ? *pBool_ : value;
    if (ImGui::Checkbox(uiTr(labelId().c_str()), &v)) {
        if (pBool_) *pBool_ = v;
        else value = v;
        markDirty();
    }
    if (!enabled_) ImGui::EndDisabled();
}

// ---- UiSlider ----

UiSlider::UiSlider() {
    defProperty(
        "value", PropMeta{"value", "slider value", 0, 0, false, true, false},
        [this](Json& o) {
            if (pInt_) o = *pInt_;
            else o = pFloat_ ? *pFloat_ : value;
            return true;
        },
        [this](const Json& v) {
            double nv = v.get<double>();
            if (minV != 0 || maxV != 0) {
                if (nv < minV) nv = minV;
                if (nv > maxV) nv = maxV;
            }
            if (pInt_) *pInt_ = (int)nv;
            else if (pFloat_) *pFloat_ = (float)nv;
            else value = (float)nv;
            return true;
        });
    defProperty(
        "min", PropMeta{"min", "range min", 0, 0, false, true, false},
        [this](Json& o) { o = minV; return true; },
        [this](const Json& v) { minV = v.get<float>(); return true; });
    defProperty(
        "max", PropMeta{"max", "range max", 0, 0, false, true, false},
        [this](Json& o) { o = maxV; return true; },
        [this](const Json& v) { maxV = v.get<float>(); return true; });
}

void UiSlider::onDraw(UiContext&) {
    if (!enabled_) ImGui::BeginDisabled();
    if (pInt_) {
        int v = *pInt_;
        const char* fmt = step > 0 ? "%d" : format.c_str();
        if (ImGui::SliderInt(uiTr(labelId().c_str()), &v, (int)minV, (int)maxV, fmt)) {
            *pInt_ = v;
            markDirty();
        }
    } else {
        float v = pFloat_ ? *pFloat_ : value;
        if (ImGui::SliderFloat(uiTr(labelId().c_str()), &v, minV, maxV, format.c_str())) {
            if (pFloat_) *pFloat_ = v;
            else value = v;
            markDirty();
        }
    }
    if (!enabled_) ImGui::EndDisabled();
}

// ---- UiCombo ----

UiCombo::UiCombo() {
    defProperty(
        "index", PropMeta{"index", "selected index", 0, 0, false, true, false},
        [this](Json& o) { o = pInt_ ? *pInt_ : index; return true; },
        [this](const Json& v) {
            int ni = v.get<int>();
            if (ni >= 0 && (items.empty() || ni < (int)items.size())) {
                if (pInt_) *pInt_ = ni;
                else index = ni;
            }
            return true;
        });
}

void UiCombo::onDraw(UiContext&) {
    if (!enabled_) ImGui::BeginDisabled();
    int cur = pInt_ ? *pInt_ : index;
    const char* curTxt = (cur >= 0 && cur < (int)items.size())
                             ? uiTr(items[cur].c_str()) : "";
    if (ImGui::BeginCombo(uiTr(labelId().c_str()), curTxt)) {
        for (int i = 0; i < (int)items.size(); ++i) {
            bool sel = (i == cur);
            if (ImGui::Selectable(uiTr(items[i].c_str()), sel)) {
                if (pInt_) *pInt_ = i;
                else index = i;
                markDirty();
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (!enabled_) ImGui::EndDisabled();
}

// ---- UiColorEdit ----

UiColorEdit::UiColorEdit() {
    defSignal("changed");
}

void UiColorEdit::onDraw(UiContext&) {
    if (!enabled_) ImGui::BeginDisabled();
    if (ImGui::ColorEdit4(uiTr(labelId().c_str()), color))
        markDirty();
    if (!enabled_) ImGui::EndDisabled();
}

// ---- UiCollapsing ----

UiCollapsing::UiCollapsing() {}

void UiCollapsing::onDraw(UiContext& ctx) {
    ImGuiTreeNodeFlags f = defaultOpen_ ? ImGuiTreeNodeFlags_DefaultOpen : 0;
    if (!ImGui::CollapsingHeader(uiTr(labelId().c_str()), f)) return;
    for (Node* c : children()) {
        if (UiNode* u = c->asUiNode()) u->drawTree(ctx);
    }
}

// ---- 类注册 ----

void registerUiBuiltins() {
    ClassDB& db = ClassDB::get();
    // 基类 UiNode/UiCustomWidget 不直接注册(抽象语义); 控件与容器注册
    db.registerClass("UiWindow", "Node", [] { return static_cast<Object*>(new UiWindow()); });
    db.registerClass("UiLabel", "Node", [] { return static_cast<Object*>(new UiLabel()); });
    db.registerClass("UiButton", "Node", [] { return static_cast<Object*>(new UiButton()); });
    db.registerClass("UiCheckbox", "Node", [] { return static_cast<Object*>(new UiCheckbox()); });
    db.registerClass("UiSlider", "Node", [] { return static_cast<Object*>(new UiSlider()); });
    db.registerClass("UiCombo", "Node", [] { return static_cast<Object*>(new UiCombo()); });
    db.registerClass("UiColorEdit", "Node", [] { return static_cast<Object*>(new UiColorEdit()); });
    db.registerClass("UiCollapsing", "Node", [] { return static_cast<Object*>(new UiCollapsing()); });
    db.registerClass("UiCustomWidget", "Node", [] { return static_cast<Object*>(new UiCustomWidget()); });
}

} // namespace engine
