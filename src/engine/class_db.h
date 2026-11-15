#pragma once
// ============================================================================
// engine/class_db.h — 类注册表(对标 Godot ClassDB; fcc.node:create 底层)
//
// 设计(refine-plan §3.2):
//   - registerClass(name, base, factory): 闭包工厂注册, 无宏代码生成
//     (§2.2③: 与 Env/TypePanelParam 同源闭包风格, 增量演进零破坏)
//   - 继承元数据: base 链上溯(isA); 属性/信号沿链聚合由派生类构造函数
//     defProperty/defSignal 天然叠加, ClassDB 不重复维护
//   - 注册名冲突 = 启动期诊断(拒绝后者, 返回 false + lastError())
//   - create(name, initProps): 工厂创建 + 初始属性注入(set 语义, 含 clamp)
// ============================================================================
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "object.h"

namespace engine {

class ClassDB {
public:
    static ClassDB& get();

    // 注册类。base="" 表示根(Object 直系); 工厂须返回 new 出的裸指针
    // (所有权归调用方/WorldTree)。同名重复注册 = false + lastError。
    bool registerClass(std::string name, std::string base,
                       std::function<Object*()> factory);

    // 创建实例并注入初始属性(props 中每个键走 Object::set; 拒绝键忽略并
    // 记入返回 JSON 的 "rejected" 数组)。未知类返回 nullptr。
    Object* create(const std::string& name, const Json& props,
                   Json* report = nullptr);

    bool isA(const std::string& className, const std::string& baseName) const;
    bool hasClass(const std::string& name) const;
    std::string baseOf(const std::string& name) const;   // "" = 根/未知
    std::vector<std::string> listClasses(const std::string& base = "") const;
    const std::string& lastError() const { return lastError_; }

    // 内建类注册(Object/Node 等; 引擎自举调用一次)
    void registerBuiltins();

private:
    ClassDB() = default;
    struct ClassEntry {
        std::string base;
        std::function<Object*()> factory;
    };
    std::map<std::string, ClassEntry> classes_;
    std::string lastError_;
};

} // namespace engine
