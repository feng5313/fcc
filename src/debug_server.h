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
//                                域: app/env/ui/overlay/particle/fbx
//   GET  /actions             → #1826 全部可调用UI动作清单(内置+插件)
//   POST /action/<name>       → #1826 同步触发UI动作(所有模式所有UI功能,
//                                主线程执行完成后返回; 语义=键盘keybind)
//   GET  /screenshot?x=&y=&w=&h= → #1822 渲染帧区域抓取(BMP 24bpp)
//
// 线程: 独立 accept 线程 + 每连接线程(上限8并发); /lua 经 PluginHost 异步
// 架构入队, 绝不阻塞主线程。
// ============================================================================
#include <string>
#include <vector>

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

// ── #1822(风主): /screenshot — 渲染帧区域抓取(BMP 24bpp) ──────────────────
// 需求: 禁止外部截屏, 只能截取 fcc 自渲染内容(图片/面板/设置窗口) —
// 全部合成于 DX11 交换链后备缓冲, 抓帧=读自己的渲染产物(非屏幕DC)。
// HTTP: GET /screenshot?x=&y=&w=&h= (w/h=0→全帧; 坐标=渲染分辨率像素)
//       → 200 image/bmp 直出 | 503 {error} (渲染线程未就绪/超时)
// 线程: HTTP连接线程提交请求+条件变量等待(≤2.5s); 渲染主循环每帧
//       Present前调 debugServerCaptureFrameTick() 消费(DX11 CopySubresource
//       →staging→Map→裁剪编码), 两线程仅经请求状态交互。
// 返回 false: 超时/并发占用/渲染未就绪。
bool debugServerCaptureFrame(int x, int y, int w, int h,
                             std::vector<uint8_t>* outBmp, int* outW, int* outH);
// 渲染主循环每帧调用(Present前): 有pending请求则执行抓帧并唤醒等待者
void debugServerCaptureFrameTick();
