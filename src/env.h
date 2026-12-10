#pragma once
// ============================================================================
// env.h — 全局变量统一单例 Env
//
// 设计:
//   聚合 g_config / g_viewer / g_dx11 / g_particleSystem 等全局状态:
//     1. 反射注册表: 按点分名字(config.clothEnabled / viewer.scale / ...)
//        注册 typed 字段(getter/setter 闭包), 提供 JSON 读写/list/dump;
//     2. config.* 全字段复用 settings 的 configToJson()/jsonToConfig()
//        全量序列化桥(150+字段零遗漏), 运行时热改走与设置面板同一路径;
//     3. 供 Lua(fcc.env_get/env_set/env_list/env_dump) 与 debug-server
//        (GET/POST /env) 实时访问、修改全部 Env 信息。
//
// 线程: get/set 可在任意线程调用(debug-server HTTP线程)。数值读写为
// 原子性可接受级别; config.* 应用与字段表操作有内部互斥锁。
// ============================================================================
#include <string>
#include <functional>
#include <map>
#include <mutex>
#include <cstdint>

// nlohmann::json 是 using 别名(不可前向声明) — 直接包含
#include <nlohmann/json.hpp>

class Env {
public:
    static Env& instance();

    using JsonRef = nlohmann::json;
    using GetFn = std::function<bool(JsonRef&)>;
    using SetFn = std::function<bool(const JsonRef&)>;

    // 注册字段(名字点分路径, 如 "viewer.scale")。setFn=nullptr → 只读。
    void registerField(const std::string& name, const std::string& type,
                       bool readOnly, GetFn get, SetFn set,
                       const std::string& desc = "");

    // 便捷注册: 值型字段(快照拷贝, 线程安全读)
    void registerFloat(const std::string& name, std::function<double()> g,
                       std::function<void(double)> s = nullptr,
                       const std::string& desc = "");
    void registerInt(const std::string& name, std::function<long long()> g,
                     std::function<void(long long)> s = nullptr,
                     const std::string& desc = "");
    void registerBool(const std::string& name, std::function<bool()> g,
                      std::function<void(bool)> s = nullptr,
                      const std::string& desc = "");
    void registerString(const std::string& name, std::function<std::string()> g,
                        std::function<void(const std::string&)> s = nullptr,
                        const std::string& desc = "");

    bool getJson(const std::string& name, JsonRef& out);   // false=字段不存在/get失败
    bool setJson(const std::string& name, const JsonRef& v); // false=不存在/只读/类型错
    bool exists(const std::string& name) const;
    size_t fieldCount() const;

    // 注销字段(engine 桥: Node 销毁时清理 node.* 命名空间)。返回删除数。
    size_t unregisterField(const std::string& name);
    size_t unregisterPrefix(const std::string& prefix);

    // 元信息列表: [{name,type,readOnly,desc},...]
    JsonRef listJson(const std::string& prefix = "") const;
    // 全量值快照: {name: value,...}
    JsonRef dumpJson(const std::string& prefix = "") const;

    // debug-server 端口记录(main 解析 --debug-server 后写入, 供 app.debugServerPort)
    int debugServerPort = 0;

private:
    Env() = default;
    void initBuiltins();  // 首次 instance() 时注册全部内置字段

    struct Field {
        std::string type;
        bool readOnly = true;
        GetFn get;
        SetFn set;
        std::string desc;
    };
    std::map<std::string, Field> fields_;
    mutable std::mutex mtx_;      // fields_ 结构与 config 应用互斥(全读写路径持锁)
    bool inited_ = false;
    int64_t startQpc_ = 0;        // 启动时刻(QPC) — app.uptime
};

// settings_ui.cpp 提供的桥(避免头文件泄漏 json 依赖)
// 定义: settings_ui.cpp (包装静态 configToJson/jsonToConfig)
namespace envbridge {
nlohmann::json ConfigToJsonSnapshot();
void ApplyConfigJson(const nlohmann::json& j);
// 单键 typed 直读(#3190 env 读放大修复): path="cat.key" → out=映射成员
// (FCC_CFG_TABLE 宏双展开与 configToJson 写侧同源; 手写区 gp/条件/动态表
//  逐键对齐)。返回 false=该键无直读覆盖(调用方退 ConfigToJsonSnapshot
//  全量快照下钻, 覆盖不足键: llm.api_key 加密/prompt_history cap/
//  display.media_volume 运行时音量联动)。
bool ConfigFieldToJson(const std::string& path, nlohmann::json& out);
}
