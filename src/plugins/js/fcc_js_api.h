// ============================================================================
// fcc_js_api.h — fcc_js_plugin.dll 专属 API (QuickJS JavaScript 桥)
//
// 插件双导出:
//   1) fcc_plugin_get_api() — 标准 FccPluginApi v53 (宿主扫描加载生命周期)
//   2) fcc_js_get_api()     — 本结构, 主体经 js_facade 懒加载转发
//      (仿 fcc_webm_api.h 门面模式; 插件缺失时主体安全降级)
//
// 线程模型: QuickJS runtime/context 仅插件 worker 线程独占。所有执行类
// 接口(setup_context/tick/eval/destroy_context)均为异步任务入队(任意线程
// 安全); poll_changes/poll_eval_result/context_count 为同步查询(各自锁)。
// ============================================================================
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define FCC_JS_API_VERSION 2

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _WIN32
  #ifdef FCC_JS_PLUGIN_BUILD
    #define FCC_JS_EXPORT __declspec(dllexport)
  #else
    #define FCC_JS_EXPORT
  #endif
#else
  #define FCC_JS_EXPORT __attribute__((visibility("default")))
#endif

typedef struct FccJsApi {
    uint32_t version;   // FCC_JS_API_VERSION

    // ---- 上下文生命周期(异步, worker线程执行) ----
    // 创建/重建上下文并执行初始化:
    //   elementsJs = JS数组字面量 [{id:"..",tag:"..",attrs:{name:value}}]
    //                (DOM初始快照; 插件内转 getElementById+setAttribute 填充)
    //   scripts    = JS源码(按序拼接执行)
    // contextId 已存在时先销毁再重建。返回 false=插件未就绪。
    bool (*setup_context)(const char* contextId, const char* elementsJs,
                          const char* scripts);
    // 销毁上下文(异步; 不存在=无操作)。
    void (*destroy_context)(const char* contextId);

    // ---- 文档时钟驱动(宿主每帧调用; 异步) ----
    // 执行到期回调: requestAnimationFrame(下帧≈t+1/60s) / setTimeout(ms)。
    // 回调内 setAttribute 效果经 poll_changes 浮现。tSec=文档时间(秒)。
    void (*tick)(const char* contextId, double tSec);

    // ---- SVG DOM 事件投递(异步, worker线程执行; v2) ----
    // 宿主命中测试后调用: targetId=元素id, eventType="click"/"mousedown"/
    // "mousemove"/"mouseover"/"mouseout"/"mouseenter"/"mouseleave"/"dblclick"/
    // "mouseup" 等浏览器事件名; x/y=SVG画布px坐标(事件对象 clientX/clientY)。
    // button=0左/1中/2右; detail=点击计数(单击1/双击2)。
    // 派发链: 元素DOM0属性(onXxx)→元素addEventListener监听→document监听
    // (stopPropagation可中断)。回调内 setAttribute → poll_changes → 宿主渲染。
    // 返回 false=插件未就绪/参数空。
    bool (*dispatch_event)(const char* contextId, const char* targetId,
                           const char* eventType, double x, double y,
                           int button, int detail);

    // ---- 属性变更排空(同步, 线程安全, 不执行JS) ----
    // 取一条待处理 setAttribute 变更; 返回 false=无更多。
    // outId/outAttr/outValue = malloc UTF-8(调用方 free_str 释放)。
    bool (*poll_change)(const char* contextId, char** outId, char** outAttr,
                        char** outValue);

    // ---- 任意代码求值(异步) ----
    // 提交代码到上下文执行; 返回任务id(>0), 结果经 poll_eval_result 收取。
    int64_t (*eval)(const char* contextId, const char* code);
    // 收取一条已完成求值结果(非阻塞): 返回任务id(>0)或0=无。
    // buf 收到结果文本(字符串原样/其他类型 stringify; 异常="ERR: "+消息)。
    int64_t (*poll_eval_result)(char* buf, int bufSize);

    // ---- 释放 poll_change 返回的字符串 ----
    void (*free_str)(const char* s);

    // ---- 诊断 ----
    int (*context_count)();          // 存活上下文数
    const char* (*runtime_version)(); // QuickJS 版本串

    void* reserved[4];
} FccJsApi;

// 插件导出入口(主体 GetProcAddress "fcc_js_get_api")
FCC_JS_EXPORT const FccJsApi* fcc_js_get_api(void);

#ifdef __cplusplus
}
#endif