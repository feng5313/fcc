// ============================================================================
// engine/node.cpp — Node 场景树实现
// 结构变更在遍历相自动转 deferred(WorldTree::postStructure); 非遍历期
// 立即应用 —— 两条路径共用同一 apply 函数, 行为一致。
// ============================================================================
#include "node.h"

#include <algorithm>
#include <cassert>

#include "world_tree.h"

namespace engine {

Node::Node() : Object() {
    // 内建属性: name(带树段合法性校验)
    defSignal("changed");
    defSignal("childAdded");
    defSignal("childRemoved");
    defProperty(
        "name", PropMeta{{"名称"}, "node name (path segment)", 0, 0, false, true, false},
        [this](Json& out) {
            out = name;
            return true;
        },
        [this](const Json& v) {
            if (!v.is_string()) return false;
            std::string s = v.get<std::string>();
            if (s.find_first_of("./") != std::string::npos || s.empty()) return false;
            if (parent_ && parent_->findChild(s) && s != name) return false;  // 同父重名
            name = s;
            return true;
        });
}

Node::~Node() {
    // 孤儿子节点随父析构(delete 语义; 树内节点经 destroy() 走正规流程)
    for (Node* c : children_) {
        c->parent_ = nullptr;
        delete c;
    }
    children_.clear();
}

// ---- 结构 ----

Node* Node::rootNode() const {
    const Node* n = this;
    while (n->parent_) n = n->parent_;
    return const_cast<Node*>(n);
}

std::string Node::path() const {
    if (!parent_) return inTree_ ? "/" + name : name;
    std::vector<std::string> segs;
    for (const Node* n = this; n; n = n->parent_) segs.push_back(n->name);
    std::string out;
    for (auto it = segs.rbegin(); it != segs.rend(); ++it) out += "/" + *it;
    return out;
}

bool Node::addChild(Node* child) {
    if (!child) { structError_ = "null child"; return false; }
    if (child == this) { structError_ = "self as child"; return false; }
    // 循环引用: child 的祖先链含 this → 拒绝
    for (Node* a = this; a; a = a->parent_)
        if (a == child) { structError_ = "cyclic reparent"; return false; }
    if (child->name.empty()) { structError_ = "empty child name"; return false; }
    if (child->name.find_first_of("./") != std::string::npos) {
        structError_ = "child name has '.' or '/'";
        return false;
    }
    if (findChild(child->name) && child->parent_ != this) {
        structError_ = "duplicate sibling name '" + child->name + "'";
        return false;
    }
    if (child->destroying_) { structError_ = "child destroying"; return false; }

    Node* me = this;
    Node* ch = child;
    auto apply = [me, ch] {
        if (ch->parent_) {
            // 先发信号再摘除: 观察者(env 桥)仍可经 findChild 寻址该节点
            ch->parent_->emit("childRemoved", Json{{"child", ch->name}, {"destroy", false}});
            auto& cs = ch->parent_->children_;
            cs.erase(std::remove(cs.begin(), cs.end(), ch), cs.end());
            ch->parent_ = nullptr;
            ch->setTreeFlag(false);
        }
        me->children_.push_back(ch);
        ch->parent_ = me;
        ch->setTreeFlag(me->inTree_ || me == WorldTree::get().root());
        // 挂入世界树首次 → onInit(deferred 应用点, 生命周期语义)
        if (ch->inTree_ && !ch->initialized_) {
            ch->initialized_ = true;
            ch->onInit();
        }
        me->emit("childAdded", Json{{"child", ch->name}});
    };
    WorldTree::runStructure(apply, me);
    return true;
}

bool Node::setParent(Node* newParent) {
    if (!newParent) {
        // 摘离成孤儿(先发信号再摘除, 观察者可寻址)
        Node* ch = this;
        auto apply = [ch] {
            if (ch->parent_) {
                ch->parent_->emit("childRemoved", Json{{"child", ch->name}, {"destroy", false}});
                auto& cs = ch->parent_->children_;
                cs.erase(std::remove(cs.begin(), cs.end(), ch), cs.end());
                ch->parent_ = nullptr;
                ch->setTreeFlag(false);
            }
        };
        WorldTree::runStructure(apply, ch);
        return true;
    }
    return newParent->addChild(this);
}

void Node::destroy() {
    if (destroying_) return;
    destroying_ = true;
    Node* self = this;
    auto apply = [self] {
        Node* p = self->parent_;
        if (p) {
            // 先发信号再摘除+销毁: 观察者(env 桥注销/destroyed 事件推送)可寻址
            p->emit("childRemoved", Json{{"child", self->name}, {"destroy", true}});
            auto& cs = p->children_;
            cs.erase(std::remove(cs.begin(), cs.end(), self), cs.end());
            self->parent_ = nullptr;
        }
        self->setTreeFlag(false);
        // 后序销毁: 先子后父
        std::function<void(Node*)> post = [&](Node* n) {
            for (Node* c : n->children_) {
                c->parent_ = nullptr;
                post(c);
            }
            n->children_.clear();
            n->onDestroy();
            delete n;
        };
        post(self);
    };
    WorldTree::runStructure(apply, this);
}

void Node::setTreeFlag(bool in) {
    inTree_ = in;
    for (Node* c : children_) c->setTreeFlag(in);
}

// ---- 寻址 ----

Node* Node::findChild(const std::string& n) const {
    for (Node* c : children_)
        if (c->name == n) return c;
    return nullptr;
}

Node* Node::find(const std::string& p) {
    if (p.empty() || p == ".") return this;
    Node* cur = this;
    size_t i = 0;
    if (p[0] == '/') {                              // 绝对寻址: 从世界树根
        cur = WorldTree::get().root();
        i = 1;
        if (p == "/") return cur;
        // root path 首段即 root 名("/world"): "/world"→root 自身, "/world/x"
        // 与 "/x" 均从 root 的子节点开始解析(宽松等价, root 名固定)
        const std::string& rn = cur->name;
        if (p.compare(1, rn.size(), rn) == 0) {
            if (p.size() == 1 + rn.size()) return cur;      // 恰为 "/<rootname>"
            if (p[1 + rn.size()] == '/') i = 1 + rn.size() + 1;
        }
    }
    while (i < p.size()) {
        size_t j = p.find('/', i);
        std::string seg = p.substr(i, (j == std::string::npos ? p.size() : j) - i);
        if (seg == "..") {
            cur = cur->parent_;
            if (!cur) return nullptr;
        } else if (!seg.empty() && seg != ".") {
            cur = cur->findChild(seg);
            if (!cur) return nullptr;
        }
        if (j == std::string::npos) break;
        i = j + 1;
    }
    return cur;
}

Node* Node::nodeById(uint64_t nid) {
    if (id() == nid) return this;
    for (Node* c : children_)
        if (Node* r = c->nodeById(nid)) return r;
    return nullptr;
}

// ---- 生命周期默认空实现(派生类重写) ----

void Node::onInit() {}
void Node::onTick(float) {}
void Node::onDraw(UiContext&) {}
bool Node::onInput(const InputEvent&) { return false; }
void Node::onDestroy() {}

// ---- 变更传播 ----

void Node::markDirty() {
    for (Node* n = this; n; n = n->parent_) {
        if (n->dirty_) break;                       // 已脏的祖先链无需重复标
        n->dirty_ = true;
    }
}

void Node::clearDirty() { dirty_ = false; }

} // namespace engine
