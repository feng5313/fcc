#pragma once
// ============================================================================
// engine/world_tree.h — 全局唯一场景图(对标 SceneTree/UWorld; §3.9.1)
//
// P0 最小版: 单根 "/world" + deferred 结构变更队列 + stepFrame(tick 相)。
// P1 追加 onDraw 渲染相; P2b-2 扩展六相管线(输入→网络drain→tick→物理快照
// 交换→效果buff→渲染提交, 权威列表见 refine-plan §3.9.1)。
//
// deferred 协议: 遍历相(traversalDepth>0)内结构变更只入队不生效, 分相
// 边界统一应用 —— 跨相结构稳定, 消灭遍历中改树的迭代器失效 UB。
// 线程: 仅主线程(§3.5 线程归属表第一条)。
// ============================================================================
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "node.h"

namespace engine {

class WorldTree {
public:
    static WorldTree& get();

    WorldTree(const WorldTree&) = delete;
    WorldTree& operator=(const WorldTree&) = delete;

    // ---- 树访问 ----
    Node* root();                          // "/world" 根节点
    Node* find(const std::string& absPath);        // "/world/a/b"; nullptr=不存在
    Node* nodeById(uint64_t id);                   // 全树按 id

    // ---- 结构变更通道(Node::addChild/setParent/destroy 内部经此) ----
    // 遍历相: 入 deferred 队列(分相边界应用); 非遍历相: 立即执行。
    // context 用于诊断(结构操作发起节点)。
    static void runStructure(std::function<void()> f, Node* context);
    void postStructure(std::function<void()> f);
    bool traversing() const { return traversalDepth_ > 0; }

    // ---- 帧驱动(P0: [deferred应用]→[tick遍历]→[deferred应用]) ----
    // 主循环每帧调用(mainThreadPump 后); tick 号由调用方给定(int64 口径)。
    void stepFrame(float dt, int64_t tick);
    int64_t tick() const { return tick_; }

    // ---- 诊断 ----
    size_t deferredCount() const { return deferred_.size(); }
    size_t nodeCount() const;              // 全树节点数(含 root)
    // 子树 JSON dump(调试/单测/序列化基础): {name,className,id,children:[...]}
    // maxDepth<0 = 不限。
    std::string dumpJson(Node* from = nullptr, int maxDepth = -1) const;

private:
    WorldTree();

    void applyDeferred();
    void tickWalk(Node* n, float dt);

    struct TraversalGuard {
        WorldTree& wt;
        explicit TraversalGuard(WorldTree& w) : wt(w) { ++wt.traversalDepth_; }
        ~TraversalGuard() { --wt.traversalDepth_; }
    };

    Node rootHolder_;                      // "/world" 根
    int64_t tick_ = 0;
    int traversalDepth_ = 0;
    std::deque<std::function<void()>> deferred_;
};

} // namespace engine
