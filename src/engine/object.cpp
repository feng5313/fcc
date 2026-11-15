// ============================================================================
// engine/object.cpp — Object 基类实现(属性反射 + Signal)
// 线程: 仅主线程(引擎红线); 诊断经返回值, 核心零日志依赖(单测友好)。
// ============================================================================
#include "object.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <utility>

namespace engine {

// emit/set 重入深度限 8(防信号环, §3.2 生命周期契约)
static thread_local int t_emitDepth = 0;
constexpr int kMaxEmitDepth = 8;

struct EmitDepthGuard {
    int& d;
    ~EmitDepthGuard() { --d; }
};

Object::EmitObserver Object::s_emitObserver = nullptr;

uint64_t Object::allocId() {
    static std::atomic<uint64_t> s_next{1};   // 0 保留无效
    return s_next.fetch_add(1, std::memory_order_relaxed);
}

uint64_t Object::nextConnId() {
    static std::atomic<uint64_t> s_next{1};
    return s_next.fetch_add(1, std::memory_order_relaxed);
}

Object::Object() : id_(allocId()) {
    defSignal("changed");      // 内建信号: set 成功触发 {key,value,old}(§3.2 契约)
}

Object::~Object() {
    // 以此对象为发射端的连接随对象消亡自动断开(slots 存于本对象);
    // 接收端闭包生命周期自理(契约)。connSig_/props_ 随之释放。
}

// ---- 属性 ----

void Object::defProperty(std::string key, PropMeta meta, GetFn get, SetFn set) {
    if (key.empty() || !get) return;                 // 无 getter 的属性不可见
    if (props_.count(key)) return;                   // 重复定义以先注册者为准
    if (meta.readOnly) set = nullptr;
    props_.emplace(std::move(key), PropSlot{std::move(meta), std::move(get), std::move(set)});
}

bool Object::hasProp(const std::string& key) const { return props_.count(key) != 0; }

const PropMeta* Object::propMeta(const std::string& key) const {
    auto it = props_.find(key);
    return it == props_.end() ? nullptr : &it->second.meta;
}

bool Object::get(const std::string& key, Json& out) const {
    auto it = props_.find(key);
    if (it == props_.end()) return false;
    return it->second.get(out);
}

bool Object::set(const std::string& key, const Json& v) {
    auto it = props_.find(key);
    if (it == props_.end()) return false;
    PropSlot& slot = it->second;
    if (!slot.set) return false;                     // 只读

    Json clamped = v;
    // 数值 clamp(§3.2: minV/maxV 含 clamp 语义; 0==0 表示不限)
    if (clamped.is_number() && !(slot.meta.minV == 0 && slot.meta.maxV == 0)) {
        double d = clamped.get<double>();
        if (d < (double)slot.meta.minV) d = (double)slot.meta.minV;
        if (d > (double)slot.meta.maxV) d = (double)slot.meta.maxV;
        // 保持整数型不退化(json int → int)
        if (clamped.is_number_integer() && d == (double)(int64_t)d)
            clamped = (int64_t)d;
        else
            clamped = d;
    }

    Json old;
    it->second.get(old);                             // set 前取旧值(桥 rename 差量用)

    if (!slot.set(clamped)) return false;            // setter 拒绝(类型不符等)
    slot.meta.dirty = true;

    // set 成功 → changed 信号(§3.2 契约; old 供桥/观察者做 rename 等差量处理)
    Json args = Json{{"key", key}, {"value", clamped}, {"old", old}};
    emit("changed", args);
    return true;
}

std::vector<PropInfo> Object::listProps() const {
    std::vector<PropInfo> out;
    out.reserve(props_.size());
    for (auto& [k, slot] : props_) out.push_back(PropInfo{k, slot.meta});
    return out;                                       // map 字典序
}

// ---- 信号 ----

void Object::defSignal(std::string sig) {
    if (sig.empty()) return;
    sigSlots_[std::move(sig)];                        // 空槽占位
}

bool Object::hasSignal(const std::string& sig) const { return sigSlots_.count(sig) != 0; }

std::vector<std::string> Object::listSignals() const {
    std::vector<std::string> out;
    out.reserve(sigSlots_.size());
    for (auto& [sig, _] : sigSlots_) out.push_back(sig);
    return out;
}

void Object::emit(const std::string& sig, const Json& args) {
    auto it = sigSlots_.find(sig);
    if (it == sigSlots_.end()) return;                // 未声明信号: 不发(契约)

    // 深度限 8: 超限断言(调试期拦截信号环)+丢弃(生产不崩)
    if (t_emitDepth >= kMaxEmitDepth) {
        assert(!"engine: emit depth > 8 (signal loop?)");
        return;
    }
    EmitDepthGuard dg{t_emitDepth};
    ++t_emitDepth;

    // 观察者先于 slots(engine_rpc 订阅推送; 异常不得逃逸进核心)
    if (s_emitObserver) {
        try {
            s_emitObserver(this, sig, args);
        } catch (...) {
            assert(!"engine: emit observer threw");
        }
    }

    // 快照后调用: 回调内 disconnect 自身安全(不失效迭代器)
    std::vector<SigSlot> snapshot = it->second;
    for (auto& slot : snapshot) {
        auto cur = std::find_if(it->second.begin(), it->second.end(),
                                [&](const SigSlot& s) { return s.connId == slot.connId; });
        if (cur == it->second.end()) continue;        // 已断开, 跳过
        try {
            slot.fn(args);
        } catch (...) {
            assert(!"engine: signal slot threw");
        }
    }
}

Connection Object::connect(const std::string& sig, std::function<void(const Json&)> fn) {
    Connection c;
    if (!fn || !hasSignal(sig)) return c;             // 未声明信号拒绝连接
    c.id = nextConnId();
    sigSlots_[sig].push_back(SigSlot{c.id, std::move(fn)});
    connSig_[c.id] = sig;
    return c;
}

void Object::disconnect(Connection c) {
    if (!c.id) return;
    auto cit = connSig_.find(c.id);
    if (cit == connSig_.end()) return;                // 已断开/不存在 = 无操作
    const std::string sig = cit->second;
    auto sit = sigSlots_.find(sig);
    if (sit != sigSlots_.end()) {
        auto& slots = sit->second;
        for (auto it = slots.begin(); it != slots.end(); ++it)
            if (it->connId == c.id) { slots.erase(it); break; }
    }
    connSig_.erase(cit);
}

} // namespace engine
