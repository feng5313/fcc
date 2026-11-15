#pragma once
// ============================================================================
// engine/object.h — 一切对象的基类(对标 UObject / Godot::Object)
//
// 设计(refine-plan §3.2, 最小签名集冻结项):
//   - 全局唯一 id(会话内稳定, u64; 压缩索引进网络帧时映射, 不直接入帧)
//   - className(): ClassDB 注册名(虚函数, 派生类重写, 非 RTTI)
//   - 属性反射: getter/setter 闭包 + PropMeta 元数据(range/hint/persist/
//     netSync/dirty)注册; set 成功后 emit("changed")
//   - Signal 信号: connect/emit/disconnect; Connection 轻量句柄; 对象销毁
//     时以其为发射端的连接自动断开(闭包随对象消亡); 接收端闭包生命周期
//     自理(lua 侧经 id 句柄守卫); emit/set 重入深度限 8, 超限断言丢弃
//
// 线程模型(§3.5 红线): 属性/信号仅主线程访问; 热路径(每帧 GPU 上传等)
// 不经属性层——属性层只做编辑/脚本入口。
// 确定性(§3.8.3 约束②): 容器仅 std::map/std::vector(遍历序确定)。
// ============================================================================
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace engine {

using Json = nlohmann::json;

// ---- §3.2 最小签名集(冻结评审项, 修改须过审) ----
using GetFn = std::function<bool(Json&)>;          // false = 无此属性
using SetFn = std::function<bool(const Json&)>;    // false = 拒绝(只读/类型不符)

struct PropMeta {
    std::string label, hint;      // i18n key / 悬停提示
    float minV = 0, maxV = 0;     // 数值范围(含 clamp; minV==0&&maxV==0 表示不限)
    bool readOnly = false, persist = true;
    bool netSync = false;         // 属性级同步标志(Entity 脏位掩码来源, P2b-2)
    bool dirty = false;           // 属性级脏位(serializeDelta 增量依据, P2b-2)
};

struct PropInfo {                 // listProps() 快照视图(PropMeta+key)
    std::string key;
    PropMeta meta;
};

struct Connection {               // 信号连接句柄(轻量, 0=无效)
    uint64_t id = 0;
    explicit operator bool() const { return id != 0; }
};

class Object {
public:
    Object();
    virtual ~Object();

    Object(const Object&) = delete;
    Object& operator=(const Object&) = delete;

    // ---- 身份 ----
    uint64_t id() const { return id_; }
    virtual const char* className() const { return "Object"; }
    virtual class Node* asNode() { return nullptr; }   // Node 重写返回 this
    std::string name;             // 寻址路径段(可中文; 禁 '.' '/' —— Node::addChild 校验)

    // ---- 属性反射 ----
    bool get(const std::string& key, Json& out) const;   // false = 无此属性/get 失败
    bool set(const std::string& key, const Json& v);     // 成功后 emit("changed",{key,value})
    bool hasProp(const std::string& key) const;
    const PropMeta* propMeta(const std::string& key) const;  // nullptr = 无
    std::vector<PropInfo> listProps() const;             // 按 key 字典序(map 保序)

    // ---- 信号 ----
    // 信号须先 defSignal 声明; Object 内建 "changed"(set 成功自动发)。
    void emit(const std::string& sig, const Json& args = nullptr);
    Connection connect(const std::string& sig, std::function<void(const Json&)> fn);
    void disconnect(Connection c);                       // 未声明/已断开 = 无操作
    bool hasSignal(const std::string& sig) const;
    std::vector<std::string> listSignals() const;        // 字典序

    // ---- emit 观察者(engine_rpc 订阅推送安装; 传 nullptr 清除) ----
    // 签名: (发射对象, 信号名, args); 在 slots 调用前触发, 异常不得逃逸。
    using EmitObserver = void (*)(const Object*, const std::string&, const Json&);
    static void setEmitObserver(EmitObserver ob) { s_emitObserver = ob; }

protected:
    void defProperty(std::string key, PropMeta meta, GetFn get, SetFn set = nullptr);
    void defSignal(std::string sig);

private:
    struct PropSlot {
        PropMeta meta;
        GetFn get;
        SetFn set;                // nullptr = 只读
    };
    struct SigSlot {
        uint64_t connId = 0;
        std::function<void(const Json&)> fn;
    };

    uint64_t id_;
    std::map<std::string, PropSlot> props_;          // key → 槽(字典序确定)
    std::map<std::string, std::vector<SigSlot>> sigSlots_;   // sig → 槽(注册序)
    std::map<uint64_t, std::string> connSig_;        // connId → sig(disconnect 定位)

    static uint64_t nextConnId();
    static uint64_t allocId();
    static EmitObserver s_emitObserver;
};

} // namespace engine
