#pragma once
// ============================================================================
// debug_server.h — --debug-server [port] HTTP 远程调试服务
//
// 端点:
//   GET  / | /help[?pretty=1] → 帮助: 全部端点+RPC域+说明
//                                (HTTP无参数默认返回help; pretty=1 缩进排版)
//   GET  /health              → {status, version, uptime}
//   GET  /env[?prefix=x]      → Env 全量值快照(可选前缀过滤)
//   GET  /env/<name>          → 单字段值
//   POST /env/<name>  body=JSON值 → 设置字段
//   POST /lua         body=lua代码 → 异步执行(fcc_lua_exec/poll), ?timeout=ms
//                                → {ok, output} (print输出+返回值)
//   POST /rpc/<domain>/<op> body=JSON参数 → fccRpcDispatch 通用 RPC
//                                域: app/env/ui/overlay/particle/fbx
//   GET  /actions             → 全部可调用UI动作清单(内置+插件)
//   POST /action/<name>       → 同步触发UI动作(所有模式所有UI功能,
//                                主线程执行完成后返回; 语义=键盘keybind)
//   GET  /screenshot?x=&y=&w=&h=[&fmt=bmp] → 渲染帧区域抓取
//                                (默认PNG; fmt=bmp 24bpp兼容, R/B已修正)
//
// 线程: 独立 accept 线程 + 每连接线程(上限8并发); /lua 经 PluginHost 异步
// 架构入队, 绝不阻塞主线程。
// ============================================================================
#include <string>
#include <vector>

#include <nlohmann/json.hpp>   // debugServerHelpJson 返回值

// 启动 HTTP 调试服务(幂等; port<=0 用默认 8620)。
// 返回实际监听端口, 失败返回 -1。
int debugServerStart(int port);

// 停止服务(进程退出路径调用; 关闭监听 socket + join 线程)
void debugServerStop();

// 是否在运行
bool debugServerRunning();

// 绑定模式: 默认仅回环(127.0.0.1); true=绑定全部接口(--host 显式跨机用)
void debugServerSetBindAll(bool v);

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

// ── help JSON 公开导出(app.help RPC 与 HTTP /help 共用) ──
nlohmann::json debugServerHelpJson();

// ── 截图PNG base64(降采样≤maxDim) — LLM多模态视觉用 ──
// 抓取默认图片显示区(viewer.imgRect) → box降采样 → PNG → base64。
// 纯内存处理不落盘; 返回false时errMsg填原因。
// includeUI=true抓backbuffer全帧层(含ImGui全部UI面板; 坐标=客户区像素,
// imgRect同为客户区系) — AI助手观察自身面板/多窗口布局用。
bool debugServerCapturePngBase64(int maxDim, std::string& pngB64, int* outW,
                                 int* outH, std::string& errMsg,
                                 bool includeUI = false);

// ── 硬盘图片文件 → PNG base64(box降采样≤maxDim) — LLM多模态读图用 ──
// 支持stb_image可解码格式(png/jpg/bmp/gif/webp/tga/pnm等), 统一转PNG
// 解决下游API mime差异; 大图自动降分辨率省token。纯内存不落盘。
bool debugServerImageFileToPngBase64(const std::wstring& path, int maxDim,
                                     std::string& pngB64, int* outW, int* outH,
                                     std::string& errMsg);

// ── RGBA缓冲 → PNG内存编码(stb_image_write RGB24) — 多帧拼图等复用 ──
bool debugServerEncodePngRgba(const std::vector<uint8_t>& rgba, int w, int h,
                              std::vector<uint8_t>* out);

// ── /screenshot — 渲染帧区域抓取 ───────────────────────────────────────────
// 需求: 禁止外部截屏, 只能截取 fcc 自渲染内容(图片/面板/设置窗口) —
// 全部合成于 DX11 交换链后备缓冲, 抓帧=读自己的渲染产物(非屏幕DC)。
// HTTP: GET /screenshot?x=&y=&w=&h=[&fmt=bmp|png] (w/h=0→全帧; 坐标=渲染
//       分辨率像素) → 200 image/png(默认) | image/bmp(fmt=bmp, 24bpp)
//       | 503 {error} (渲染线程未就绪/超时/并发占用)
// 格式: 默认 PNG(RGB 24bpp, stb_image_write 内存编码); fmt=bmp 保留兼容。
// 后备缓冲=DXGI_FORMAT_B8G8R8A8_UNORM(B,G,R,A), 取通道须做 B/R 交换。
// 线程: HTTP连接线程提交请求+条件变量等待(≤2.5s), 唤醒后在本线程做 PNG/BMP
//       压缩编码(不占渲染帧预算); 渲染主循环每帧 Present 前调
//       debugServerCaptureFrameTick() 消费(DX11 CopySubresource→staging→Map
//       →BGRA→RGBA 转储), 两线程仅经请求状态交互。
// 返回 false: 超时/并发占用/渲染未就绪。
// (#2219 风主令) fullFrame=true: 抓 swapchain backbuffer 全帧(**含 ImGui
// 全部UI层**) — Present 前同帧提交 Copy 无 flip 阻挡; 坐标=客户区像素。
bool debugServerCaptureFrame(int x, int y, int w, int h, bool asBmp,
                             std::vector<uint8_t>* outImg, int* outW, int* outH,
                             bool fullFrame = false);
// (#2219 风主令) ImGui 窗口列举/指定窗口截图 — HTTP /ui_windows 与
// /window_screenshot?name= 的实现(渲染线程下一帧 tick 快照, ≤1帧延迟)。
bool debugServerUiWindows(nlohmann::json* out, std::string& err);
bool debugServerUiWindowShot(const std::string& name, bool asBmp,
                             std::vector<uint8_t>* outImg, int* outW, int* outH,
                             std::string& err);
// 渲染主循环每帧调用(Present前): 有pending请求则执行抓帧并唤醒等待者
void debugServerCaptureFrameTick();
// 是否有截图请求待消费 — 主循环空闲休眠的唤醒条件(否则截图饿死超时)
bool debugServerCapturePending();

// 序16: 注册本域唤醒源（采集请求）— 主循环进帧前调用一次。
void debugServerRegisterWakeSources();
// 序16: 唤醒源注册表快照（/wake 端点）— 全部源+实时判据+命中计数。
bool debugServerWakeSnapshot(nlohmann::json* out);

// ── debug-server API 的进程内等价实现 ──
// HTTP 端点与 lua fcc.* API 共用同一实现, 保证两侧行为一致。
// 重启进程(newArgs 空=原命令行重放; 非空=绝对exe路径+新参数串)。
bool debugServerRestartProcess(const std::string& newArgs,
                               std::string& outLaunch, std::string& outWorkDir,
                               std::string& errMsg);
// 截图保存到文件(fmt "png"(默认)|"bmp"; explicitRect=false 默认 viewer.imgRect)
bool debugServerScreenshotToFile(const std::string& pathUtf8,
                                 const std::string& fmt,
                                 bool explicitRect, int x, int y, int w, int h,
                                 int* outW, int* outH, std::string& errMsg);

// ── 全屏粒子(FS)层 debug-server API ─────────────────────────────────────
// FS层=独立全屏RT渲染的第二粒子系统发射器产物(DComp合成呈现), 不进主
// swapchain后备缓冲 → /screenshot 抓不到; 本组API直读FS渲染回读缓冲。
// HTTP: GET  /fs_screenshot?x=&y=&w=&h=[&fmt=bmp] → FS层区域抓取(默认PNG)
// RPC:  domain "fs":
//         op "list"       → {ok, count, active, rt:[w,h], world:[w,h],
//                            emitters:[{id,type,rate,max,tex,mode,
//                                       viewAngle,pos,size,vfx}...]}
//         op "screenshot" → args {path?, fmt?, x?,y?,w?,h?}
//                           path=写文件返回{ok,w,h,path};
//                           无path=返回{ok,w,h,png_b64}(lua侧自存)
// lua:  fcc.rpc('particle','fs_list') / fcc.rpc('fs','screenshot',{...})
// 实现: main_dx11.cpp 渲染worker帧产出时经seqlock桥发布最近FS帧,
//       HTTP/lua线程拷贝(撕裂重试≤4次), PNG/BMP编码在本连接线程。
bool debugServerFsFrameSnapshot(std::vector<uint8_t>& out, int& w, int& h,
                                int reqX, int reqY, int reqW, int reqH);
// FS层截图(进程内等价实现, fccRpcDispatch的fs域+lua fcc.rpc共用):
// pathUtf8非空=编码后写文件; 否则pngB64返回PNG的base64(lua侧自存)。
// fmt "png"(默认)|"bmp"; reqW/H<=0→满幅。返回false时errMsg填原因。
bool debugServerFsScreenshot(const std::string& pathUtf8,
                             const std::string& fmt,
                             int reqX, int reqY, int reqW, int reqH,
                             int* outW, int* outH,
                             std::string& pngB64, std::string& errMsg);
