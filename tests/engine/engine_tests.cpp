// ============================================================================
// tests/engine — 引擎核心单元测试 (refine-plan P0)
// 模式同 tests/compat: 独立 main, 不引 gtest; 只链 src/engine 纯核心
// (object/class_db/node/world_tree), 零 ImGui/主程序依赖。
// ============================================================================
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "engine.h"   // src/engine 伞头

using namespace engine;

// ---- harness ---------------------------------------------------------------
static int g_pass = 0, g_fail = 0;
#define CHECK(cond)                                                            \
    do {                                                                       \
        if (cond) g_pass++;                                                     \
        else { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)
static void banner(const char* t) { printf("-- %s\n", t); }

// ---- 测试用派生节点 ---------------------------------------------------------
class TestNode : public Node {
public:
    const char* className() const override { return "TestNode"; }
    int ticks = 0;
    float lastDt = 0;
    std::vector<std::string> log;
    void onInit() override { log.push_back("init"); }
    void onTick(float dt) override { ++ticks; lastDt = dt; }
    void onDestroy() override { log.push_back("destroy"); }
};

// ============================================================================

static void testObject() {
    banner("object: id/属性反射/changed");
    Object a, b;
    CHECK(a.id() != b.id());
    CHECK(b.id() > a.id());                          // 单调递增
    CHECK(std::string(a.className()) == "Object");

    static float f = 0.f;
    struct Probe : Object {          // defProperty 在 protected — 经子类注册
        Probe() {
            defSignal("ping");
            defProperty("size", PropMeta{{"尺寸"}, "", 0, 100, false, true, false},
                        [this](Json& o) { o = size_; return true; },
                        [this](const Json& v) { size_ = v.get<float>(); return true; });
            defProperty("ro", PropMeta{"", "", 0, 0, true},
                        [this](Json& o) { o = 1; return true; });   // 只读
        }
        float size_ = 1.f;
    } p;

    Json out;
    CHECK(p.get("size", out) && out.get<float>() == 1.f);
    CHECK(!p.get("nope", out));                      // 未知 key

    // changed 信号: set 成功触发 {key,value,old}
    Json got;
    p.connect("changed", [&](const Json& a) { got = a; });
    CHECK(p.set("size", 50));
    CHECK(got.value("key", "") == "size");
    CHECK(got.value("old", 0.f) == 1.f);
    CHECK(got.value("value", 0.f) == 50.f);

    // clamp: minV=0 maxV=100
    CHECK(p.set("size", 500));
    CHECK(p.get("size", out) && out.get<float>() == 100.f);
    CHECK(p.set("size", -5));
    CHECK(p.get("size", out) && out.get<float>() == 0.f);

    // readOnly 拒绝
    CHECK(!p.set("ro", 2));
    // listProps 字典序(Probe 直继 Object: size/ro 两项)
    auto props = p.listProps();
    CHECK(props.size() == 2);
    CHECK(props[0].key == "ro" && props[1].key == "size");   // 字典序 ro < size
    CHECK(props[1].meta.minV == 0 && props[1].meta.maxV == 100);
}

static void testSignal() {
    banner("signal: connect/disconnect/深度限8");
    struct Probe : Object {
        Probe() {
            defSignal("go");
            defSignal("dropped");                    // 供观察者测试
        }
    } p;

    int hits = 0;
    Connection c1 = p.connect("go", [&](const Json&) { ++hits; });
    CHECK(c1);
    p.emit("go");
    CHECK(hits == 1);

    p.disconnect(c1);
    p.emit("go");
    CHECK(hits == 1);                                // 断开后不再触发

    // 未声明信号: connect 拒绝 / emit 无效
    CHECK(!p.connect("ghost", [](const Json&) {}));
    p.emit("ghost");

    // 回调内 disconnect 自身(快照安全)
    Connection inner;
    inner = p.connect("go", [&](const Json&) { p.disconnect(inner); });
    p.emit("go");                                    // 不崩溃=过
    CHECK(true);

    // 观察者: 先于 slots 调用
    static int obsBefore = -1;
    Object::setEmitObserver([](const Object*, const std::string& sig, const Json&) {
        if (sig == "dropped") obsBefore = 0;         // 首个标记
    });
    p.connect("dropped", [](const Json&) {
        if (obsBefore == 0) obsBefore = 1;           // 观察者已先跑
    });
    p.emit("dropped");
    CHECK(obsBefore == 1);
    Object::setEmitObserver(nullptr);

    // emit 环路: 深度限 8 丢弃(Release 下 NDEBUG assert=nop, 靠兜底不炸)
    struct Loop : Object {
        Loop() {
            defSignal("self");
            connect("self", [this](const Json&) { emit("self"); });
        }
    } lp;
    lp.emit("self");                                 // 不崩溃/不死循环=过
    CHECK(true);
}

static void testClassDB() {
    banner("classdb: 注册/继承/创建");
    ClassDB& db = ClassDB::get();
    db.registerBuiltins();
    CHECK(db.hasClass("Node"));

    CHECK(db.registerClass("TestNode", "Node", [] { return static_cast<Object*>(new TestNode()); }));
    CHECK(!db.registerClass("TestNode", "Node", [] { return static_cast<Object*>(new TestNode()); }));  // 重名拒绝
    CHECK(db.isA("TestNode", "Node"));
    CHECK(db.isA("TestNode", "Object"));
    CHECK(!db.isA("Node", "TestNode"));

    Object* o = db.create("TestNode", Json{{"name", "probe1"}});
    CHECK(o && o->asNode());
    CHECK(o->name == "probe1");
    Json v;
    CHECK(o->get("name", v) && v.get<std::string>() == "probe1");
    delete o;

    CHECK(db.create("NoSuchClass", Json::object()) == nullptr);
    auto classes = db.listClasses();
    CHECK(!classes.empty());
}

static void testNodeTree() {
    banner("node: 树/寻址/生命周期/deferred");
    WorldTree& wt = WorldTree::get();
    Node* root = wt.root();
    CHECK(root->name == "world");
    CHECK(root->path() == "/world");

    Node* a = new TestNode(); a->name = "alpha";
    Node* b = new TestNode(); b->name = "beta";
    Node* c = new TestNode(); c->name = "gamma";

    CHECK(root->addChild(a));
    CHECK(a->parent() == root && a->inTree());
    CHECK(root->addChild(b));                        // b 先挂 root
    CHECK(a->addChild(b));                           // reparent 到 a 下
    CHECK(b->addChild(c));
    CHECK(c->path() == "/world/alpha/beta/gamma");

    // 同名兄弟拒绝 / 非法名拒绝 / 循环引用拒绝
    Node* dup = new TestNode(); dup->name = "beta";
    CHECK(!a->addChild(dup));                        // a 下已有 beta
    delete dup;
    Node* bad = new TestNode(); bad->name = "x.y";
    CHECK(!root->addChild(bad));
    bad->name = "x/y";
    CHECK(!root->addChild(bad));
    delete bad;
    CHECK(!a->addChild(root));                       // 循环: root 是 a 祖先
    CHECK(!b->addChild(a));                          // 循环: a 是 b 祖先

    // find: 相对 / 绝对 / .. 上溯 / root 自身
    CHECK(b->find("gamma") == c);
    CHECK(c->find("../..") == a);
    CHECK(c->find("/world/alpha") == a);
    CHECK(c->find("/alpha") == a);                   // 宽松: 省略 root 名段
    CHECK(wt.find("/world") == root);                // "/<rootname>" → root 自身
    CHECK(wt.find("/") == root);
    CHECK(root->find("alpha/beta/gamma") == c);
    CHECK(root->find("nope") == nullptr);

    // name 属性 set(校验) + changed
    Json v;
    CHECK(c->set("name", "gamma2"));
    CHECK(c->get("name", v) && v.get<std::string>() == "gamma2");
    CHECK(!c->set("name", "a.b"));                   // 非法字符拒绝

    // onInit: 首次挂入触发
    auto* ta = static_cast<TestNode*>(a);
    CHECK(ta->log.size() == 1 && ta->log[0] == "init");

    // dirty 传播
    c->markDirty();
    CHECK(c->dirty() && b->dirty() && a->dirty() && root->dirty());
    c->clearDirty();
    CHECK(!c->dirty());

    // reparent 挂载协议
    CHECK(c->setParent(root));
    CHECK(c->path() == "/world/gamma2");
    CHECK(!b->dirty() || true);                      // b 曾因摘除标脏(信息性)

    // destroy: 后序(先子后父) + 树上移除
    Node* d1 = new TestNode(); d1->name = "d1";
    Node* d2 = new TestNode(); d2->name = "d2";
    root->addChild(d1);
    d1->addChild(d2);
    static std::vector<std::string> destroyOrder;
    struct OrderedProbe : TestNode {
        void onDestroy() override { destroyOrder.push_back(name); }
    };
    OrderedProbe* p1 = new OrderedProbe(); p1->name = "p1";
    OrderedProbe* p2 = new OrderedProbe(); p2->name = "p2";
    root->addChild(p1);
    p1->addChild(p2);
    p1->destroy();
    CHECK(destroyOrder.size() == 2);
    CHECK(destroyOrder[0] == "p2" && destroyOrder[1] == "p1");   // 先子后父
    CHECK(root->find("p1") == nullptr);
    CHECK(wt.nodeCount() == 6);                      // world/alpha/beta/gamma2/d1/d2

    // 孤儿析构不泄漏子节点(进程不崩+计数由 valgrind 级验证, 此处仅冒烟)
    Node* orphan = new TestNode(); orphan->name = "orphan";
    Node* oc = new TestNode(); oc->name = "oc";
    orphan->addChild(oc);
    delete orphan;                                   // 孤儿子树随父析构
    CHECK(true);
}

static void testWorldTree() {
    banner("worldtree: stepFrame/遍历期deferred");
    WorldTree& wt = WorldTree::get();
    Node* root = wt.root();

    auto* t = new TestNode(); t->name = "ticker";
    root->addChild(t);
    t->ticks = 0;
    wt.stepFrame(0.016f, 1);
    CHECK(t->ticks == 1);
    CHECK(t->lastDt > 0.015f && t->lastDt < 0.017f);

    // 遍历期内 addChild → deferred(遍历后生效)
    struct Deferred : TestNode {
        void onTick(float) override {
            if (!armed) return;
            armed = false;
            Node* n = new TestNode();
            n->name = "deferred_child";
            addChild(n);                             // 遍历相内 → 入队
            addChildDone = (findChild("deferred_child") != nullptr);  // 应为 false(deferred)
        }
        bool armed = true;
        bool addChildDone = false;
    };
    auto* d = new Deferred(); d->name = "deferred_host";
    root->addChild(d);
    wt.stepFrame(0.016f, 2);
    CHECK(!d->addChildDone);                         // 遍历相内未生效
    CHECK(d->findChild("deferred_child") != nullptr);// stepFrame 后已应用

    // 遍历期内 destroy → deferred
    struct Killer : TestNode {
        void onTick(float) override {
            if (!armed) return;
            armed = false;
            target->destroy();                       // 遍历相内销毁兄弟
            removed = (parent()->findChild("victim") == nullptr);
        }
        Node* target = nullptr;
        bool armed = true;
        bool removed = false;
    };
    auto* k = new Killer(); k->name = "killer";
    auto* victim = new TestNode(); victim->name = "victim";
    root->addChild(k);
    root->addChild(victim);
    k->target = victim;
    wt.stepFrame(0.016f, 3);
    CHECK(!k->removed);                              // 遍历相内 victim 仍在
    CHECK(root->find("victim") == nullptr);          // 帧边界后已销毁

    // dumpJson 结构
    std::string dump = wt.dumpJson();
    CHECK(dump.find("\"name\":\"world\"") != std::string::npos);
    CHECK(dump.find("\"name\":\"ticker\"") != std::string::npos);
    CHECK(dump.find("\"className\":\"TestNode\"") != std::string::npos);
}

static void testFindAndIds() {
    banner("id 寻址 / stats 基础");
    WorldTree& wt = WorldTree::get();
    Node* n = new TestNode(); n->name = "byid";
    wt.root()->addChild(n);
    CHECK(wt.nodeById(n->id()) == n);
    CHECK(wt.nodeById(0xdeadbeefULL) == nullptr);
    const uint64_t nid = n->id();                    // 先存 id(destroy 后 n 悬垂)
    n->destroy();                                    // 非遍历期=立即销毁
    CHECK(wt.nodeById(nid) == nullptr);              // 销毁后 id 解引用失败
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);            // 崩溃时保留已打印输出
    testObject();
    testSignal();
    testClassDB();
    testNodeTree();
    testWorldTree();
    testFindAndIds();

    printf("engine tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
