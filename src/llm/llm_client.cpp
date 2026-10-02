// ============================================================================
// llm_client.cpp — OpenAI 兼容 API 客户端实现(net::postStream + SSE解析)
// ============================================================================
#include "llm_client.h"

#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>   // ERROR_CANCELLED(1223)
#else
#ifndef ERROR_CANCELLED
#define ERROR_CANCELLED 1223L
#endif
#endif

#include "../log.h"
#include "../net/net_http.h"

namespace llm {

nlohmann::json Msg::toJson() const {
    nlohmann::json j;
    j["role"] = role;
    if (!imageB64Png.empty()) {
        // 多模态: text + image_url(base64 data URI)
        nlohmann::json content = nlohmann::json::array();
        content.push_back({{"type", "text"}, {"text", text}});
        content.push_back({{"type", "image_url"},
                           {"image_url", {{"url", "data:image/png;base64," +
                                                    imageB64Png}}}});
        j["content"] = std::move(content);
    } else {
        j["content"] = text;
    }
    if (extra.is_object()) {
        for (auto it = extra.begin(); it != extra.end(); ++it)
            j[it.key()] = it.value();   // tool_calls/tool_call_id等
    }
    return j;
}

// 本地/内网URL判定(绕过系统代理直连)
bool isLocalUrl(const std::string& url) {
    // 提取主机名: scheme://host[:port]/path
    size_t pos = url.find("://");
    size_t start = (pos == std::string::npos) ? 0 : pos + 3;
    size_t end = url.find('/', start);
    if (end == std::string::npos) end = url.size();
    // 去userinfo
    size_t at = url.find('@', start);
    if (at != std::string::npos && at < end) start = at + 1;
    // 去端口(IPv6 [..])
    std::string host;
    size_t colon = url.rfind(':', end == url.size() ? end : end);
    // 简化: 先取host:port子串再裁端口
    std::string hp = url.substr(start, end - start);
    if (!hp.empty() && hp[0] == '[') {
        // IPv6 [::1]
        size_t rb = hp.find(']');
        host = hp.substr(1, rb == std::string::npos ? hp.size() - 1 : rb - 1);
    } else {
        size_t c = hp.rfind(':');
        host = (c == std::string::npos) ? hp : hp.substr(0, c);
    }
    if (host == "localhost" || host == "127.0.0.1" || host == "::1" ||
        host == "0.0.0.0")
        return true;
    if (host.find('.') == std::string::npos) return true;   // 主机名(如epyc)
    // 内网IPv4段
    auto startsWith = [&host](const char* p) {
        return host.compare(0, strlen(p), p) == 0;
    };
    if (startsWith("10.") || startsWith("192.168.")) return true;
    if (startsWith("172.")) {
        // 172.16-31.x.x
        size_t d2 = host.find('.', 4);
        if (d2 != std::string::npos) {
            int seg = atoi(host.substr(4, d2 - 4).c_str());
            if (seg >= 16 && seg <= 31) return true;
        }
    }
    return false;
}

namespace {

// 请求体构建
nlohmann::json buildRequestBody(const ChatParams& p,
                                const std::vector<Msg>& messages) {
    nlohmann::json body;
    body["model"] = p.model;
    nlohmann::json msgs = nlohmann::json::array();
    for (const auto& m : messages) msgs.push_back(m.toJson());
    body["messages"] = std::move(msgs);
    // Qwen3采样约定(thinking-on: 0.6/0.95; off: 0.001/1.0; 切勿greedy)
    float temp = p.temperature >= 0 ? p.temperature
                                    : (p.reasoning ? 0.6f : 0.001f);
    float topP = p.topP >= 0 ? p.topP : (p.reasoning ? 0.95f : 1.0f);
    body["temperature"] = temp;
    body["top_p"] = topP;
    if (p.maxTokens > 0) body["max_tokens"] = p.maxTokens;
    body["stream"] = p.stream;
    // Qwen3思考开关(sglang chat_template_kwargs; 兼容忽略未知字段的服务端)
    body["chat_template_kwargs"] = {{"enable_thinking", p.reasoning}};
    if (p.tools.is_array() && !p.tools.empty()) body["tools"] = p.tools;
    return body;
}

// 单条SSE data json → 增量分发; 返回false=[DONE]
struct SseAccum {
    ChatResult result;
    // tool_calls按index累积
    std::map<int, ToolCall> toolAccum;

    // 返回: 0=继续 1=[DONE] 
    int feed(const nlohmann::json& chunk, const StreamCallbacks& cb) {
        if (!chunk.is_object()) return 0;
        if (!chunk.contains("choices") || !chunk["choices"].is_array() ||
            chunk["choices"].empty())
            return 0;
        const auto& choice = chunk["choices"][0];
        if (choice.contains("delta") && choice["delta"].is_object()) {
            const auto& delta = choice["delta"];
            // reasoning(OpenAI/阿里: reasoning_content; vLLM: reasoning)
            const char* reasonKeys[] = {"reasoning_content", "reasoning"};
            for (const char* k : reasonKeys) {
                if (delta.contains(k) && delta[k].is_string() &&
                    !delta[k].get<std::string>().empty()) {
                    const std::string& t = delta[k].get<std::string>();
                    result.reasoning += t;
                    if (cb.onReasoning) cb.onReasoning(t);
                    break;
                }
            }
            if (delta.contains("content") && delta["content"].is_string()) {
                const std::string& t = delta["content"].get<std::string>();
                if (!t.empty()) {
                    result.content += t;
                    if (cb.onContent) cb.onContent(t);
                }
            }
            // tool_calls增量: [{index, id?, function:{name?, arguments?}}]
            if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
                for (const auto& tc : delta["tool_calls"]) {
                    if (!tc.is_object()) continue;
                    int idx = tc.value("index", 0);
                    ToolCall& slot = toolAccum[idx];
                    if (tc.contains("id") && tc["id"].is_string())
                        slot.id = tc["id"].get<std::string>();
                    if (tc.contains("function") && tc["function"].is_object()) {
                        const auto& fn = tc["function"];
                        if (fn.contains("name") && fn["name"].is_string())
                            slot.name += fn["name"].get<std::string>();
                        if (fn.contains("arguments") &&
                            fn["arguments"].is_string())
                            slot.arguments += fn["arguments"].get<std::string>();
                    }
                }
            }
        }
        return 0;
    }
};

// SSE流解析器: 喂入网络分块 → 行拆分 → SseAccum
void feedSseChunk(SseAccum& acc, std::string& lineBuf, const char* data,
                  size_t len, const StreamCallbacks& cb, bool& done) {
    lineBuf.append(data, len);
    size_t pos = 0;
    while (!done) {
        size_t nl = lineBuf.find('\n', pos);
        if (nl == std::string::npos) break;
        std::string line = lineBuf.substr(pos, nl - pos);
        pos = nl + 1;
        // 去CR
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line.compare(0, 6, "data: ") != 0) {
            // 非SSE(错误页/非流式JSON整体): 累积到content供诊断
            continue;
        }
        std::string payload = line.substr(6);
        if (payload == "[DONE]") { done = true; break; }
        nlohmann::json chunk =
            nlohmann::json::parse(payload, nullptr, false);
        if (chunk.is_discarded()) continue;
        acc.feed(chunk, cb);
    }
    lineBuf.erase(0, pos);
}

// 一次完整请求(stream或非stream)
ChatResult requestOnce(const ChatParams& p, const std::vector<Msg>& messages,
                       const StreamCallbacks& cb,
                       const std::atomic<bool>* cancel) {
    ChatResult rv;
    nlohmann::json body = buildRequestBody(p, messages);
    std::string url = p.apiUrl;
    // 规范化: 去尾'/'再拼 /chat/completions
    while (!url.empty() && url.back() == '/') url.pop_back();
    url += "/chat/completions";
    net::HttpHeaders headers;
    headers.emplace_back("Authorization", "Bearer " + p.apiKey);
    headers.emplace_back("Accept", p.stream ? "text/event-stream" : "application/json");

    SseAccum acc;
    std::string lineBuf;
    bool done = false;
    auto onData = [&](const char* d, size_t n) -> bool {
        if (cancel && cancel->load(std::memory_order_relaxed)) return false;
        feedSseChunk(acc, lineBuf, d, n, cb, done);
        return !done;   // [DONE]后停止下载
    };
    net::HttpResult r = net::postStream(
        url, body.dump(), headers, p.timeoutMs, cancel, isLocalUrl(url), onData);
    rv.httpStatus = r.status;
    // ERROR_CANCELLED(1223) 两种来源: ①用户取消(cancel置位/onData提前退出)
    // ②[DONE]正常结束(feedSseChunk置done→onData返回false停止下载;
    //   net层此时会把status抹0)。
    // done=true时流式内容已解析完整 → 跳过全部错误分支, 走正常解析路径。
    if (r.err == ERROR_CANCELLED && !done) {
        rv.error = "cancelled";
        return rv;
    }
    if (r.err != 0 && r.err != ERROR_CANCELLED) {
        rv.error = "network error " + std::to_string(r.err);
        return rv;
    }
    bool doneOk = (r.err == ERROR_CANCELLED && done);   // [DONE]正常结束
    if (!doneOk && (r.status < 200 || r.status >= 300)) {
        // 错误响应体(截断)
        std::string bodyStr = r.body.size() > 2000
                                  ? r.body.substr(0, 2000) + "..."
                                  : r.body;
        rv.error = "http " + std::to_string(r.status) + ": " + bodyStr;
        return rv;
    }
    if (!p.stream) {
        // 非流式: 整体JSON
        nlohmann::json j = nlohmann::json::parse(r.body, nullptr, false);
        if (j.is_discarded()) { rv.error = "invalid json response"; return rv; }
        if (j.contains("choices") && !j["choices"].empty()) {
            const auto& msg = j["choices"][0].value(
                "message", nlohmann::json::object());
            if (msg.contains("content") && msg["content"].is_string())
                rv.content = msg["content"].get<std::string>();
            const char* reasonKeys[] = {"reasoning_content", "reasoning"};
            for (const char* k : reasonKeys) {
                if (msg.contains(k) && msg[k].is_string()) {
                    rv.reasoning = msg[k].get<std::string>();
                    break;
                }
            }
            if (msg.contains("tool_calls") && msg["tool_calls"].is_array()) {
                for (const auto& tc : msg["tool_calls"]) {
                    ToolCall t;
                    t.id = tc.value("id", "");
                    if (tc.contains("function") &&
                        tc["function"].is_object()) {
                        t.name = tc["function"].value("name", "");
                        t.arguments = tc["function"].value("arguments", "");
                    }
                    if (!t.name.empty()) rv.toolCalls.push_back(std::move(t));
                }
            }
        }
        rv.ok = true;
        return rv;
    }
    // 流式: 累积结果(r.body含全部SSE, acc已增量解析; 若onData未收到完整流
    // — postStream在done=false时返回完整body, 兜底再全量喂一次)
    if (!done && !acc.result.content.empty() == false && !lineBuf.empty()) {
        // 残余行(无尾换行的最后一条data)
        std::string rest = lineBuf;
        if (rest.compare(0, 6, "data: ") == 0) {
            std::string payload = rest.substr(6);
            if (payload != "[DONE]") {
                nlohmann::json chunk =
                    nlohmann::json::parse(payload, nullptr, false);
                if (!chunk.is_discarded()) acc.feed(chunk, cb);
            }
        }
    }
    // 若流式未产出任何content/tool_calls且body是完整JSON对象(服务端忽略
    // stream参数) → 走非流式解析
    if (acc.result.content.empty() && acc.toolAccum.empty() &&
        !r.body.empty() && r.body[0] == '{') {
        nlohmann::json j = nlohmann::json::parse(r.body, nullptr, false);
        if (!j.is_discarded() && j.contains("choices")) {
            const auto& msg = j["choices"][0].value(
                "message", nlohmann::json::object());
            if (msg.contains("content") && msg["content"].is_string())
                acc.result.content = msg["content"].get<std::string>();
            if (msg.contains("tool_calls") && msg["tool_calls"].is_array()) {
                for (const auto& tc : msg["tool_calls"]) {
                    ToolCall t;
                    t.id = tc.value("id", "");
                    if (tc.contains("function") &&
                        tc["function"].is_object()) {
                        t.name = tc["function"].value("name", "");
                        t.arguments = tc["function"].value("arguments", "");
                    }
                    if (!t.name.empty())
                        acc.result.toolCalls.push_back(std::move(t));
                }
            }
        }
    }
    // tool_calls排序输出
    for (auto& [idx, tc] : acc.toolAccum)
        if (!tc.name.empty()) acc.result.toolCalls.push_back(tc);
    rv.content = std::move(acc.result.content);
    rv.reasoning = std::move(acc.result.reasoning);
    rv.toolCalls = std::move(acc.result.toolCalls);
    rv.ok = true;
    return rv;
}

} // namespace

ChatResult chatCompletion(const ChatParams& p, const std::vector<Msg>& messages,
                          const StreamCallbacks& cb,
                          const std::atomic<bool>* cancel) {
    ChatResult rv;
    if (p.apiUrl.empty() || p.model.empty()) {
        rv.error = "api url / model not configured";
        return rv;
    }
    if (p.stream) {
        rv = requestOnce(p, messages, cb, cancel);
        if (!rv.ok && rv.httpStatus == 400) {
            // 服务端可能不支持stream/字段 → 非流式重试
            ChatParams p2 = p;
            p2.stream = false;
            rv = requestOnce(p2, messages, cb, cancel);
        }
    } else {
        rv = requestOnce(p, messages, cb, cancel);
    }
    return rv;
}

bool listModels(const std::string& apiUrl, const std::string& apiKey,
                std::vector<std::string>& out, std::string& err) {
    out.clear();
    std::string url = apiUrl;
    while (!url.empty() && url.back() == '/') url.pop_back();
    url += "/models";
    net::HttpHeaders headers;
    headers.emplace_back("Authorization", "Bearer " + apiKey);
    net::HttpResult r = net::get(url, headers, 15000);
    if (!r.ok()) {
        err = "http error: status=" + std::to_string(r.status) +
              " err=" + std::to_string(r.err);
        if (!r.body.empty()) err += " body: " + r.body.substr(0, 500);
        return false;
    }
    nlohmann::json j = nlohmann::json::parse(r.body, nullptr, false);
    if (j.is_discarded() || !j.contains("data") || !j["data"].is_array()) {
        err = "invalid /models response";
        return false;
    }
    for (const auto& m : j["data"]) {
        std::string id = m.value("id", "");
        if (!id.empty()) out.push_back(id);
    }
    return true;
}

} // namespace llm
