// ============================================================================
// js_facade.h — 主体侧 fcc_js_plugin.dll (QuickJS) 懒加载门面 (#3363)
//
// 仿 webm_facade 模式: 插件 DLL 由构建默认产出(内置), 启动扫描线程异步
// 加载生命周期(PluginHost); 本门面共享同一模块实例(LoadLibrary 计数),
// 主体经 fcc_js_get_api 转发。插件缺失/未初始化时全部安全降级(false/空)。
// API 语义见 plugins/js/fcc_js_api.h; 所有接口线程安全。
// ============================================================================
#pragma once
#include <string>
#include <vector>

namespace js {

// 插件可用性(首次调用懒加载一次; 之后缓存)
bool available();
// QuickJS 版本串(插件缺失="unavailable")
const char* quickjsVersion();

// ---- SVG 内嵌脚本上下文(contextId=文档键, 换图销毁旧上下文) ----
// elementsJson = JS 数组字面量 [{id,tag,attrs:{name:value}}](DOM 快照)
// scripts = SVG <script> 内容(按出现序拼接)
bool setupSvgContext(const std::string& contextId,
                     const std::string& elementsJson,
                     const std::string& scripts);
void destroySvgContext(const std::string& contextId);
// 每帧驱动文档时钟: 执行到期 rAF/setTimeout(异步, 效果经 drainChanges 浮现)
void tickSvgContext(const std::string& contextId, double tSec);

// ---- (#3363交互) SVG DOM 事件投递(异步, worker执行监听器) ----
// 宿主命中测试后调用: targetId=元素id, type=click/mousedown/mousemove/
// mouseover/mouseout/mouseenter/mouseleave/dblclick/mouseup 浏览器事件名;
// x/y=SVG画布px(事件对象 clientX/clientY); button=0左/1中/2右; detail=点击计数。
bool dispatchSvgEvent(const std::string& contextId, const std::string& targetId,
                      const std::string& type, double x, double y,
                      int button = 0, int detail = 1);

// ---- setAttribute 变更排空(每帧调用, 线程安全, 不执行 JS) ----
struct Change { std::string id, attr, value; };
std::vector<Change> drainChanges(const std::string& contextId);

// ---- 任意代码求值(RPC/调试): 异步提交返回任务id(0=失败) ----
// pollEvalResult 收取一条完成结果(返回任务id; 0=无), 文本入 buf。
int64_t eval(const std::string& contextId, const std::string& code);
int64_t pollEvalResult(char* buf, int bufSize);

} // namespace js