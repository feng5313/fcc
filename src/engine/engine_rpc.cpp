// ============================================================================
// engine_rpc.cpp — Node/Entity 引擎通用 JSON RPC 通道 + Env 桥
//
// 线程(§3.5 红线):
//   - engineRpcDispatch 任意线程可调, 内部 mainThreadSync 路由主线程执行;
//     树/订阅表/事件队列仅主线程访问, 零锁。
//   - Env 桥 getter/setter 闭包捕获节点 id(非裸指针): 经 mainThreadSync
//     路由主线程再解引用 —— 桥字段注销与节点销毁同点完成后, 旧闭包查
//     id 失败自然失效, 杜绝 HTTP 线程竞态 UAF。
//
// Env 桥命名: 树路径 '/' 换 '.' → "node.<path>.<key>"; persist=false 不入桥。
// ============================================================================
#include "engine_rpc.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "engine.h"
#include "ui_node.h"
#include "../env.h"
#include "../i18n.h"
#include "../main_dispatch.h"

namespace engine {

// UI 子树宿主: "/world/ui"(惰性创建; 主循环渲染段每帧经 uiDrawAll 遍历)
Node* uiRoot() {
    Node* root = WorldTree::get().root();
    if (Node* ui = root->findChild("ui")) return ui;
    Node* ui = new Node();
    ui->name = "ui";
    root->addChild(ui);
    return ui;
}

void uiDrawAll(UiContext& ctx) {
    Node* ui = uiRoot();
    for (Node* c : ui->children())
        if (UiNode* u = c->asUiNode()) u->drawTree(ctx);
}

namespace {

// ---- 订阅表 / 事件队列(仅主线程) ----
struct SubRef {
    uint64_t subId;
    uint64_t nodeId;
    std::string sig;
};
std::vector<SubRef> s_subs;
std::deque<Json> s_events;
size_t s_dropped = 0;
uint64_t s_nextSubId = 1;
constexpr size_t kMaxQueueEvents = 1024;

void pushEvent(Json ev) {
    if (s_events.size() >= kMaxQueueEvents) {
        s_events.pop_front();                        // 溢出丢最旧
        ++s_dropped;
    }
    s_events.push_back(std::move(ev));
}

Node* resolveNode(const Json& a) {
    if (a.contains("id") && a["id"].is_number_unsigned())
        return WorldTree::get().nodeById(a["id"].get<uint64_t>());
    if (a.contains("path") && a["path"].is_string() && !a["path"].get<std::string>().empty())
        return WorldTree::get().find(a["path"].get<std::string>());
    return nullptr;
}

Json nodeInfo(const Node* n) {
    Json j = Json{{"id", n->id()},
                  {"className", n->className()},
                  {"name", n->name},
                  {"path", n->path()},
                  {"inTree", n->inTree()},
                  {"dirty", n->dirty()}};
    Json kids = Json::array();
    for (const Node* c : n->children()) kids.push_back(c->name);
    j["children"] = std::move(kids);
    return j;
}

// ---- Env 桥 ----
// 闭包只捕获 id+key, 查不到节点返回 false(节点销毁后桥字段残留在极小窗口
// 内安全失效; childRemoved 观察者同步注销, 残留窗口≈0)。
std::string bridgePrefixOf(const std::string& absPath) {
    std::string flat;
    for (char c : absPath)
        flat += (c == '/') ? '.' : c;
    if (!flat.empty() && flat.front() == '.') flat.erase(0, 1);
    return "node." + flat;
}

void bridgeRegisterSubtree(Node* n) {
    if (!n->inTree()) return;
    Env& env = Env::instance();
    const uint64_t nid = n->id();
    for (const PropInfo& pi : n->listProps()) {
        if (!pi.meta.persist) continue;
        const std::string fname = bridgePrefixOf(n->path()) + "." + pi.key;
        const std::string pkey = pi.key;
        const bool ro = pi.meta.readOnly;
        Env::GetFn getter = [nid, pkey](Json& out) {
            return fcc::mainThreadSync<bool>(
                [&] {
                    Node* t = WorldTree::get().nodeById(nid);
                    return t && t->get(pkey, out);
                },
                false, 2000);
        };
        Env::SetFn setter;                            // 空=只读
        if (!ro) {
            setter = [nid, pkey](const Json& v) {
                return fcc::mainThreadSync<bool>(
                    [&] {
                        Node* t = WorldTree::get().nodeById(nid);
                        return t && t->set(pkey, v);
                    },
                    false, 2000);
            };
        }
        env.registerField(fname, "json", ro, std::move(getter), std::move(setter),
                          std::string("engine bridge: ") + n->className() + "." + pkey);
    }
    for (Node* c : n->children()) bridgeRegisterSubtree(c);
}

void bridgeUnregisterSubtree(Node* n) {
    // 调用时点: 先 emit 后摘除/销毁 —— n 仍在树上, path 有效, 可递归整棵子树
    Env::instance().unregisterPrefix(bridgePrefixOf(n->path()) + ".");
    for (Node* c : n->children()) bridgeUnregisterSubtree(c);
}

// ---- emit 观察者(订阅推送 + Env 桥维护; 主线程) ----
void emitObserver(const Object* obj, const std::string& sig, const Json& args) {
    const uint64_t oid = obj->id();

    // 1) 订阅推送
    for (const SubRef& s : s_subs)
        if (s.nodeId == oid && s.sig == sig)
            pushEvent(Json{{"subId", s.subId}, {"id", oid}, {"sig", sig}, {"args", args}});

    // 2) Env 桥维护
    Node* n = const_cast<Object*>(obj)->asNode();
    if (!n) return;
    if (sig == "childAdded") {
        if (args.contains("child") && args["child"].is_string()) {
            if (Node* c = n->findChild(args["child"].get<std::string>()))
                bridgeRegisterSubtree(c);
        }
    } else if (sig == "childRemoved") {
        if (args.contains("child") && args["child"].is_string()) {
            if (Node* c = n->findChild(args["child"].get<std::string>())) {
                // 销毁: 通知全部订阅该节点的 sub 并移除订阅(防悬垂推送)
                if (args.value("destroy", false)) {
                    for (auto it = s_subs.begin(); it != s_subs.end();) {
                        if (it->nodeId == c->id()) {
                            pushEvent(Json{{"subId", it->subId},
                                            {"id", c->id()},
                                            {"sig", "destroyed"},
                                            {"args", nullptr}});
                            it = s_subs.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                bridgeUnregisterSubtree(c);
            }
        }
    } else if (sig == "changed" && args.value("key", "") == "name" && n->inTree()) {
        // rename: 旧前缀注销(args.old=旧名) + 新路径重注册子树
        const std::string oldName = args.value("old", "");
        if (!oldName.empty() && n->parent()) {
            Env::instance().unregisterPrefix(bridgePrefixOf(n->parent()->path() + "/" + oldName) + ".");
            bridgeRegisterSubtree(n);
        }
    }
}

// ---- op 分发(仅主线程) ----
Json dispatchMain(const std::string& op, const std::string& argsStr) {
    Json args = Json::object();
    if (!argsStr.empty()) {
        try {
            args = Json::parse(argsStr);
        } catch (...) {
            return Json{{"error", "invalid json args"}};
        }
        if (!args.is_object()) args = Json::object();
    }
    WorldTree& wt = WorldTree::get();

    if (op == "classes") {
        return ClassDB::get().listClasses();
    }
    if (op == "create") {
        const std::string cls = args.value("class", std::string("Node"));
        // 解析父节点(缺省 /world): "parentId" 数字 或 "parent" 兼容
        // string 路径 / 数字 id(两条字段都到时 parentId 优先)
        Node* parent = nullptr;
        if (args.contains("parentId") && args["parentId"].is_number_unsigned())
            parent = wt.nodeById(args["parentId"].get<uint64_t>());
        else if (args.contains("parent")) {
            if (args["parent"].is_string()) {
                const std::string pp = args["parent"].get<std::string>();
                parent = pp.empty() ? wt.root() : wt.find(pp);
            } else if (args["parent"].is_number_unsigned()) {
                parent = wt.nodeById(args["parent"].get<uint64_t>());
            }
        }
        if (!parent) parent = wt.root();
        Json report;
        Object* obj = ClassDB::get().create(cls, args.value("props", Json::object()), &report);
        if (!obj) return Json{{"error", ClassDB::get().lastError()}};
        Node* n = obj->asNode();
        if (!n) {
            delete obj;
            return Json{{"error", "class '" + cls + "' is not a Node"}};
        }
        // 显式 name 优先(props 注入次之), 缺省自动名
        const std::string wantName = args.value("name", std::string());
        if (!wantName.empty()) n->name = wantName;
        if (n->name.empty()) n->name = "node_" + std::to_string(n->id());
        if (!parent->addChild(n)) {
            const std::string e = parent->lastStructError();
            delete n;
            return Json{{"error", "addChild: " + e}};
        }
        Json out = Json{{"id", n->id()}, {"path", n->path()}, {"className", n->className()}};
        if (report.contains("rejected")) out["rejected"] = report["rejected"];
        return out;
    }
    if (op == "find" || op == "info") {
        Node* n = args.is_object() && !args.empty() ? resolveNode(args) : wt.root();
        if (!n) return Json{nullptr};
        return op == "find" ? Json{{"id", n->id()},
                                   {"className", n->className()},
                                   {"name", n->name},
                                   {"path", n->path()}}
                            : nodeInfo(n);
    }
    if (op == "get") {
        Node* n = resolveNode(args);
        if (!n) return Json{{"error", "node not found"}};
        const std::string key = args.value("key", std::string());
        Json v;
        if (!n->get(key, v)) return Json{{"error", "no property '" + key + "'"}};
        return Json{{"value", std::move(v)}};
    }
    if (op == "set") {
        Node* n = resolveNode(args);
        if (!n) return Json{{"error", "node not found"}};
        const std::string key = args.value("key", std::string());
        if (!args.contains("value")) return Json{{"error", "missing value"}};
        if (!n->set(key, args["value"]))
            return Json{{"error", "set rejected: '" + key + "'"}};
        n->markDirty();
        return Json{{"ok", true}};
    }
    if (op == "list_props") {
        Node* n = resolveNode(args);
        if (!n) return Json{{"error", "node not found"}};
        Json arr = Json::array();
        for (const PropInfo& pi : n->listProps()) {
            arr.push_back(Json{{"key", pi.key},
                               {"label", pi.meta.label},
                               {"hint", pi.meta.hint},
                               {"min", pi.meta.minV},
                               {"max", pi.meta.maxV},
                               {"readOnly", pi.meta.readOnly},
                               {"persist", pi.meta.persist},
                               {"netSync", pi.meta.netSync},
                               {"dirty", pi.meta.dirty}});
        }
        return arr;
    }
    if (op == "list_signals") {
        Node* n = resolveNode(args);
        if (!n) return Json{{"error", "node not found"}};
        Json arr = Json::array();
        for (const std::string& s : n->listSignals()) arr.push_back(s);
        return arr;
    }
    if (op == "emit") {
        Node* n = resolveNode(args);
        if (!n) return Json{{"error", "node not found"}};
        const std::string sig = args.value("sig", std::string());
        if (sig.empty()) return Json{{"error", "missing sig"}};
        n->emit(sig, args.value("args", Json(nullptr)));
        return Json{{"ok", true}};
    }
    if (op == "on") {
        Node* n = resolveNode(args);
        if (!n) return Json{{"error", "node not found"}};
        const std::string sig = args.value("sig", std::string());
        if (sig.empty() || !n->hasSignal(sig)) return Json{{"error", "unknown signal '" + sig + "'"}};
        const uint64_t subId = s_nextSubId++;
        s_subs.push_back(SubRef{subId, n->id(), sig});
        return Json{{"subId", subId}};
    }
    if (op == "off") {
        const uint64_t subId = args.value("subId", (uint64_t)0);
        auto it = std::find_if(s_subs.begin(), s_subs.end(),
                               [&](const SubRef& s) { return s.subId == subId; });
        if (it == s_subs.end()) return Json{{"error", "unknown subId"}};
        s_subs.erase(it);
        return Json{{"ok", true}};
    }
    if (op == "poll_events") {
        Json arr = Json::array();
        for (const Json& e : s_events) arr.push_back(e);
        Json out = Json{{"events", std::move(arr)}, {"dropped", s_dropped}};
        s_events.clear();
        s_dropped = 0;
        return out;
    }
    if (op == "destroy") {
        Node* n = resolveNode(args);
        if (!n) return Json{{"error", "node not found"}};
        if (n == wt.root()) return Json{{"error", "cannot destroy root"}};
        const uint64_t nid = n->id();
        n->destroy();
        return Json{{"ok", true}, {"id", nid}};
    }
    if (op == "rename") {
        Node* n = resolveNode(args);
        if (!n) return Json{{"error", "node not found"}};
        const std::string newName = args.value("name", std::string());
        if (!n->set("name", newName)) return Json{{"error", "rename rejected"}};
        return Json{{"ok", true}, {"path", n->path()}};
    }
    if (op == "tree") {
        Node* from = wt.root();
        if (args.contains("path") && args["path"].is_string() && !args["path"].get<std::string>().empty()) {
            from = wt.find(args["path"].get<std::string>());
            if (!from) return Json{{"error", "path not found"}};
        }
        const int depth = args.value("depth", -1);
        Json out;
        try {
            out = Json::parse(wt.dumpJson(from, depth));
        } catch (...) {
            return Json{{"error", "dump failed"}};
        }
        return out;
    }
    if (op == "stats") {
        return Json{{"nodes", wt.nodeCount()},
                     {"deferred", wt.deferredCount()},
                     {"subs", s_subs.size()},
                     {"events", s_events.size()},
                     {"tick", wt.tick()}};
    }
    return Json{{"error", "unknown op '" + op + "'"}};
}

} // namespace

const char* engineRpcDispatch(const char* op, const char* jsonArgs) {
    static thread_local std::string buf;
    const std::string ops = op ? op : "";
    const std::string as = jsonArgs ? jsonArgs : "";
    std::string r = fcc::mainThreadSync<std::string>(
        [&] { return dispatchMain(ops, as).dump(); },
        std::string("{\"error\":\"main thread timeout\"}"));
    buf = std::move(r);
    return buf.c_str();
}

void engineBootstrap() {
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    ClassDB::get().registerBuiltins();
    registerUiBuiltins();                            // P1: UI 控件类
    uiSetI18n([](const char* key) { return I18n::instance().tr(key); });
    uiRoot();                                        // "/world/ui" 宿主(bridge 桥接)
    Object::setEmitObserver(&emitObserver);
    bridgeRegisterSubtree(WorldTree::get().root());
}

} // namespace engine
