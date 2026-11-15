#pragma once
// ============================================================================
// engine/node.h — 场景树节点(对标 Godot Node; UI/粒子/3D 共用同一树协议)
//
// 设计(refine-plan §3.2/§3.9.1):
//   - parent/children 只读视图; 结构变更(add/setParent/destroy)在遍历相
//     (onTick/onInput/onDraw 内)自动转 WorldTree deferred 队列, 分相边界
//     统一应用(对标 queue_free) —— 消灭遍历中改树的迭代器失效 UB
//   - 寻址(§3.2 规则): '/' 分隔树路径, 首字符 '/'=从世界树根绝对寻址,
//     否则相对本节点; '.' 点分为 Env 桥平铺命名空间专用, 不混用;
//     name 禁 '.' '/'(addChild 校验); 同父下名字唯一
//   - 生命周期虚函数(主线程): onInit(首次挂入世界树)/onTick/onDraw/
//     onInput(返回 true=消费)/onDestroy(后序: 先子后父)
//   - dirty 变更传播(吸收 PanelPushShadow 语义): markDirty 自身+祖先链
// ============================================================================
#include <string>
#include <vector>

#include "object.h"
#include "ui_context.h"

// 宏污染防护: photo_editor/editor.h 定义了函数式宏 markDirty()(全局命名),
// 先于本头包含时 Node::markDirty 声明被展开破坏(C2059)。标准 push/pop 手法
// 在本头作用域内摘除, 头外原样归还。
#ifdef markDirty
#pragma push_macro("markDirty")
#undef markDirty
#define ENGINE_NODE_RESTORE_MARKDIRTY
#endif

namespace engine {

class WorldTree;

class Node : public Object {
public:
    Node();
    ~Node() override;

    const char* className() const override { return "Node"; }
    Node* asNode() override { return this; }
    virtual class UiNode* asUiNode() { return nullptr; }   // UiNode 重写

    // ---- 树结构(children 只读视图; 勿直接改 vector) ----
    Node* parent() const { return parent_; }
    const std::vector<Node*>& children() const { return children_; }
    Node* rootNode() const;                 // 最顶层祖先(未挂树=自身)
    bool inTree() const { return inTree_; }  // 是否挂在世界树(含祖先链)
    std::string path() const;               // 绝对路径 "/world/a/b"; 孤儿= "name"

    // 结构变更(遍历相内自动 deferred; 返回 false=拒绝并附原因 lastStructError())
    bool addChild(Node* child);             // child 自动脱离旧父; 循环引用/重名/非法名拒绝
    bool setParent(Node* newParent);        // reparent 挂载协议; nullptr=摘离成孤儿
    void destroy();                         // deferred: 摘离 + 后序 onDestroy + delete
    const std::string& lastStructError() const { return structError_; }

    // 挂载目标便捷(载具/骨骼/挂点统一协议, §3.9.1)
    bool attachTo(Node* socket) { return setParent(socket); }

    // ---- 寻址 ----
    // "a/b/c" 相对本节点; "/world/a" 绝对; "." 自身; ".." 父; 找不到 nullptr
    Node* find(const std::string& path);
    Node* findChild(const std::string& name) const;   // 直接子节点按名查
    Node* nodeById(uint64_t id);            // 子树内按 id 查(含自身)

    // ---- 生命周期(WorldTree 分相调用, 主线程) ----
    virtual void onInit();                  // 首次挂入世界树时
    virtual void onTick(float dt);
    virtual void onDraw(UiContext& ctx);
    virtual bool onInput(const InputEvent& ev);   // 返回 true=消费
    virtual void onDestroy();               // destroy 应用时(先子后父)

    // ---- 变更传播 ----
    bool dirty() const { return dirty_; }
    void markDirty();                       // 自身+祖先链标脏
    void clearDirty();                      // 消费侧清自身

protected:
    friend class WorldTree;

    void setTreeFlag(bool in);              // WorldTree 应用挂载/摘离时递归维护
    Node* parent_ = nullptr;
    std::vector<Node*> children_;
    bool inTree_ = false;
    bool initialized_ = false;              // onInit 是否已触发
    bool destroying_ = false;               // destroy 防重入
    bool dirty_ = false;
    std::string structError_;
};

} // namespace engine

// 归还宏(见文件头部宏污染防护)
#ifdef ENGINE_NODE_RESTORE_MARKDIRTY
#pragma pop_macro("markDirty")
#undef ENGINE_NODE_RESTORE_MARKDIRTY
#endif
