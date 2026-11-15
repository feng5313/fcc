// ============================================================================
// engine/class_db.cpp — ClassDB 实现
// ============================================================================
#include "class_db.h"

#include <algorithm>

// registerBuiltins() 需要 Node 工厂 —— node.h 仅依赖 object.h, 无环
#include "node.h"

namespace engine {

ClassDB& ClassDB::get() {
    static ClassDB s_inst;
    return s_inst;
}

bool ClassDB::registerClass(std::string name, std::string base,
                            std::function<Object*()> factory) {
    if (name.empty() || !factory) {
        lastError_ = "classdb: empty name or null factory";
        return false;
    }
    if (classes_.count(name)) {
        lastError_ = "classdb: duplicate class name '" + name + "'";
        return false;                                // 启动期冲突诊断(拒绝后者)
    }
    if (!base.empty() && !classes_.count(base) && base != "Object" &&
        base != "Node") {
        // base 未注册且非内建根 → 拒绝(继承链完整性)
        lastError_ = "classdb: base class '" + base + "' not registered";
        return false;
    }
    classes_.emplace(std::move(name), ClassEntry{std::move(base), std::move(factory)});
    return true;
}

Object* ClassDB::create(const std::string& name, const Json& props, Json* report) {
    auto it = classes_.find(name);
    if (it == classes_.end()) {
        lastError_ = "classdb: unknown class '" + name + "'";
        return nullptr;
    }
    Object* obj = it->second.factory();
    if (!obj) {
        lastError_ = "classdb: factory returned null for '" + name + "'";
        return nullptr;
    }
    if (report) *report = Json::object();
    if (props.is_object()) {
        for (auto it2 = props.begin(); it2 != props.end(); ++it2) {
            if (!obj->set(it2.key(), it2.value())) {
                if (report) (*report)["rejected"].push_back(it2.key());
            }
        }
    }
    return obj;
}

bool ClassDB::isA(const std::string& className, const std::string& baseName) const {
    if (className == baseName) return true;
    std::string cur = className;
    // 沿 base 链上溯(深度限 64 防环)
    for (int i = 0; i < 64; ++i) {
        auto it = classes_.find(cur);
        if (it == classes_.end()) {
            // 内建根: Object/Node 无登记项
            if (cur == "Object" && baseName == "Object") return true;
            if (cur == "Node" && (baseName == "Node" || baseName == "Object")) return true;
            return cur == baseName;
        }
        cur = it->second.base;
        if (cur.empty()) return baseName == "Object";
        if (cur == baseName) return true;
    }
    return false;
}

bool ClassDB::hasClass(const std::string& name) const {
    return classes_.count(name) != 0;
}

std::string ClassDB::baseOf(const std::string& name) const {
    auto it = classes_.find(name);
    return it == classes_.end() ? std::string() : it->second.base;
}

std::vector<std::string> ClassDB::listClasses(const std::string& base) const {
    std::vector<std::string> out;
    out.reserve(classes_.size());
    for (auto& [name, _] : classes_) {
        if (base.empty() || isA(name, base)) out.push_back(name);
    }
    return out;                                       // map 字典序
}

void ClassDB::registerBuiltins() {
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    // 内建根类(Node 由 node.h 提供; Object 抽象不直接实例化)
    registerClass("Node", "Object", [] { return static_cast<Object*>(new Node()); });
}

} // namespace engine
