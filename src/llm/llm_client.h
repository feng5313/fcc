#pragma once
// ============================================================================
// llm_client.h — OpenAI 兼容 API 客户端(流式SSE)
//
// 端点: POST {apiUrl}/chat/completions (apiUrl如 http://host:8080/v1)
// 协议要点(参考 sglang/vLLM/Qwen3 服务):
//   - SSE流: "data: {json}\n"行, data: [DONE]结束
//   - delta.content / delta.reasoning_content(或reasoning) 增量
//   - delta.tool_calls[]: 按index增量累积(id/name/arguments拼接)
//   - Qwen3思考: chat_template_kwargs.enable_thinking;
//     thinking-on: temp=0.6 top_p=0.95; thinking-off: temp=0.001 top_p=1.0
//   - 多模态: content=[{type:text},{type:image_url,image_url:{url:"data:image/png;base64,..."}}]
// 线程: 仅worker线程调用(同步阻塞网络IO)。
// ============================================================================
#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace llm {

// 对话消息(OpenAI格式构建器)
struct Msg {
    std::string role;          // system/user/assistant/tool
    std::string text;          // 文本内容
    std::string imageB64Png;   // 附加截图PNG base64(user消息, 多模态; 空=无)
    nlohmann::json extra;      // tool_calls(assistant)/tool_call_id(tool)等
    nlohmann::json toJson() const;
};

struct ToolCall {
    std::string id;
    std::string name;
    std::string arguments;   // JSON字符串(增量拼接结果)
};

// 流式增量回调(可空)
struct StreamCallbacks {
    std::function<void(const std::string&)> onReasoning;
    std::function<void(const std::string&)> onContent;
};

struct ChatResult {
    bool ok = false;
    std::string error;        // 失败原因
    int httpStatus = 0;
    std::string content;      // 最终回答
    std::string reasoning;    // 思考过程
    std::vector<ToolCall> toolCalls;
};

struct ChatParams {
    std::string apiUrl;       // 基础URL(…/v1)
    std::string apiKey;
    std::string model;
    float temperature = -1.f; // <0=按reasoning自动(0.6/0.001)
    float topP = -1.f;        // <0=自动(0.95/1.0)
    int maxTokens = 30000;
    bool reasoning = false;   // Qwen3 enable_thinking
    bool stream = true;
    nlohmann::json tools;     // 可选: OpenAI tools定义数组
    int timeoutMs = 300000;   // 长生成需要大超时
};

// 发起chat completion(SSE流式解析; 流式失败自动回退非流式重试一次)
ChatResult chatCompletion(const ChatParams& p, const std::vector<Msg>& messages,
                          const StreamCallbacks& cb,
                          const std::atomic<bool>* cancel);

// GET {apiUrl}/models → 模型名列表(连通性测试)
bool listModels(const std::string& apiUrl, const std::string& apiKey,
                std::vector<std::string>& out, std::string& err);

// URL主机是否本地/内网(localhost/127./10./192.168./172.16-31./无点主机名)
bool isLocalUrl(const std::string& url);

} // namespace llm
