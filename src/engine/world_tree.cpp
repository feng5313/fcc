// ============================================================================
// engine/world_tree.cpp — WorldTree 实现
// ============================================================================
#include "world_tree.h"

#include <cassert>

namespace engine {

WorldTree& WorldTree::get() {
    static WorldTree s_inst;
    return s_inst;
}

WorldTree::WorldTree() : rootHolder_() {
    rootHolder_.name = "world";
    rootHolder_.inTree_ = true;
    rootHolder_.initialized_ = true;       // 根随树自举, 不触发 onInit 协议
}

Node* WorldTree::root() { return &rootHolder_; }

Node* WorldTree::find(const std::string& absPath) {
    if (absPath.empty() || absPath[0] != '/') return nullptr;
    return rootHolder_.find(absPath);
}

Node* WorldTree::nodeById(uint64_t id) { return rootHolder_.nodeById(id); }

void WorldTree::postStructure(std::function<void()> f) { deferred_.push_back(std::move(f)); }

void WorldTree::runStructure(std::function<void()> f, Node* /*context*/) {
    WorldTree& wt = get();
    if (wt.traversing()) {
        wt.postStructure(std::move(f));    // 遍历相: 入队, 分相边界应用
    } else {
        f();                              // 非遍历相: 立即生效
    }
}

void WorldTree::applyDeferred() {
    // 队列内的 apply 可能再投递新结构变更 —— 迭代直至排空(上限防御)
    for (int round = 0; round < 64 && !deferred_.empty(); ++round) {
        std::deque<std::function<void()>> cur;
        cur.swap(deferred_);
        for (auto& f : cur) f();
    }
    assert(deferred_.empty() && "worldtree: deferred queue not drained (structure loop?)");
}

void WorldTree::stepFrame(float dt, int64_t tick) {
    tick_ = tick;
    applyDeferred();                       // 相 0: 帧间投递的结构变更
    {
        TraversalGuard g{*this};           // tick 相: 遍历保护(deferred 生效)
        tickWalk(&rootHolder_, dt);
    }
    applyDeferred();                       // 相边界: 遍历期投递的结构变更
}

void WorldTree::tickWalk(Node* n, float dt) {
    n->onTick(dt);
    // 遍历期结构变更已 deferred, children_ 稳定, 引用迭代安全
    for (Node* c : n->children_) tickWalk(c, dt);
}

size_t WorldTree::nodeCount() const {
    size_t count = 0;
    std::function<void(const Node*)> walk = [&](const Node* n) {
        ++count;
        for (const Node* c : n->children()) walk(c);
    };
    walk(&rootHolder_);
    return count;
}

std::string WorldTree::dumpJson(Node* from, int maxDepth) const {
    std::function<Json(const Node*, int)> ser = [&](const Node* n, int depth) -> Json {
        Json j = Json{{"name", n->name},
                      {"className", n->className()},
                      {"id", n->id()}};
        if (maxDepth < 0 || depth < maxDepth) {
            Json arr = Json::array();
            for (const Node* c : n->children()) arr.push_back(ser(c, depth + 1));
            j["children"] = std::move(arr);
        }
        return j;
    };
    return ser(from ? from : &rootHolder_, 0).dump();
}

} // namespace engine
