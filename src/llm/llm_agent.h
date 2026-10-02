#pragma once
// ============================================================================
// llm_agent.h — AI助手 Agent(工具循环)
//
// 面向用户指令的自主执行器: 会话历史 + OpenAI function calling 工具循环。
// 工具: fcc_rpc(软件全部RPC) / screenshot(多模态截图) / lua(脚本)。
//
// 线程模型: 常驻 worker 线程 + 条件变量。startChat 仅取消当前轮并投递
// 新指令(绝不阻塞调用线程/绝不 join — 主线程调用无死锁风险); 唯一 join
// 在进程退出 shutdown()。
//
// 调用方: AI助手窗口(llm_ui) + debug-server /rpc/llm/*(rpcLlm)。
// ============================================================================
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace llm {

// 事件流水条目(UI渲染/增量拉取共用)
struct AgentEvent {
    int index = 0;         // 绝对序号(0基, 不因环形挤出回退)
    std::string time;      // HH:MM:SS.mm
    std::string type;      // user/assistant/tool_call/tool_result/status/error
    std::string text;
    std::string imageB64Png;   // 多模态截图缩略图(UI显示; 仅保留最近数张)
};

// 发起新一轮对话(运行中则中止当前轮、接续新指令)。返回false=参数空。
bool startChat(const std::string& prompt);

// 请求取消当前轮(异步, worker 自行收尾)
void stopChat();

// 清空会话历史+事件(运行中先取消等待 worker 收尾)
void clearSession();

nlohmann::json getStatus();               // {state,step,max_steps,elapsed_ms,
                                          //  event_total,last_tool,streaming}
nlohmann::json getEvents(int fromIdx);    // 增量事件 {total, events:[...]}
nlohmann::json getHistory();              // 会话历史摘要
nlohmann::json configJson();              // 当前LLM配置(含local标记)
bool applyConfig(const nlohmann::json& cfg);  // 写 g_config + settingsSave

// UI高效渲染: 一次拷贝全部事件(fromIdx起), total=绝对总数
std::vector<AgentEvent> eventsSnapshot(int fromIdx, int* total);

// UI实时显示: 当前轮流式文本(思考+回答拼接; 空串=无)
std::string streamingSnapshot();

// 进程退出: 取消 + join worker(唯一阻塞点)
void shutdown();

// 工具定义(OpenAI function calling)公开导出(llm.tools RPC/调试用)
nlohmann::json toolDefsPub(bool vision);

} // namespace llm

// ── llm RPC域(fccRpcDispatch("llm", op, args) 分发目标) ──
// op: chat{prompt} / status / events{from} / history / stop / clear /
//     config{url?,model?,api_key?,vision?,reasoning?,...}(无参=读) / tools
namespace fccrpc {
bool rpcLlm(const char* op, const nlohmann::json& args, nlohmann::json& out);
} // namespace fccrpc
