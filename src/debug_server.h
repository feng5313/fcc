#pragma once
// ============================================================================
// debug_server.h — #1815 --debug-server [port] HTTP 远程调试服务
//
// 端点:
//   GET  /                    → 端点说明 JSON
//   GET  /health              → {status, version, uptime}
//   GET  /env[?prefix=x]      → Env 全量值快照(可选前缀过滤)
//   GET  /env/<name>          → 单字段值
//   POST /env/<name>  body=JSON值 → 设置字段
//   POST /lua         body=lua代码 → 异步执行(fcc_lua_exec/poll), ?timeout=ms
//                                → {ok, output} (print输出+返回值)
//   POST /rpc/<domain>/<op> body=JSON参数 → fccRpcDispatch 通用 RPC
//
// 线程: 独立 accept 线程 + 每连接线程(上限8并发); /lua 经 PluginHost 异步
// 架构入队, 绝不阻塞主线程。
// ============================================================================
#include <string>

// 启动 HTTP 调试服务(幂等; port<=0 用默认 8620)。
// 返回实际监听端口, 失败返回 -1。
int debugServerStart(int port);

// 停止服务(进程退出路径调用; 关闭监听 socket + join 线程)
void debugServerStop();

// 是否在运行
bool debugServerRunning();

// --host 客户端模式: POST body 到 http://host:port/path, 返回响应 body。
// 成功 true; 连接失败/超时返回 false(errMsg 填原因)。
// host: "127.0.0.1" / "192.168.1.5" (hostport 已拆分)
bool debugServerHttpPost(const std::string& host, int port,
                         const std::string& path, const std::string& body,
                         int timeoutMs, std::string& respBody,
                         std::string& errMsg);

// lua 结果共享 stash: 主循环 --lua pump 弹到"非本任务"结果时转入此处,
// debug-server 等待者按 taskid 认领(跨线程结果路由, 防丢)。
void debugServerStashLuaResult(int64_t taskId, const char* output);
