// ============================================================================
// editor_internal.h — (#3175 refine2 §3项6) editor.cpp 域拆分内部头
//
// 用途: editor.cpp 拆出子域文件(editor_stratum.cpp 等)后, 部分原 static 内部
// 函数仍需被 editor.cpp 残留代码或其他子域文件调用 → 在此声明(去 static, 外部
// 链接)。EditorState(EditorContext)/Layer 等公共类型经 editor.h 提供; 公共符号
// 一律留在 editor.h, 本头仅承载内部链接函数, 不对外暴露。
// ============================================================================
#pragma once
#include "editor.h"

namespace editor {

// ---- stratum 子域(editor_stratum.cpp)跨单元内部函数 ----
// 惰性页背景管线(#2944): 与 stratum 派生资源管线同块拆分, 互相调用。
bool pageHasBackgroundLayer(const EditorContext& ctx, int page);
void releaseNonDisplayLayers(EditorContext& ctx);
bool editorReadFileBytesUtf8(const std::string& path, std::vector<uint8_t>& out);
void cancelPageBgRequest(EditorContext& ctx);
void pollPageBackground(EditorContext& ctx);
// (refine3#3) 页背景请求线程体: 三处 std::thread 入口共用(顶层异常装甲,
// 失败也完成 pageBgDone 握手 — 见 editor_stratum.cpp 定义处注释)。
void editorPageBgFetch(const std::string& req, EditorContext& ctx);
// stratum 分层渲染管线(#15106/#15112): keep 集签名/新鲜度/挖洞谓词。
uint64_t stratumKeepSig(const std::vector<int>& keep);
uint64_t stratumKeepSigM(const std::vector<int>& keep, int M);
void layerStratumKeep(const Layer& l, std::vector<int>& keep);
bool layerIsStratumTarget(const Layer& l);
bool layerStratumFresh(const Layer& l);
bool layerStratumReplaced(const Layer& l);
// 子集容差挖洞: editorTextBakeApplied(text 子域)与 editorStratumSyncPage 共用。
bool stratumTrySubsetHole(Layer& l, EditorContext& ctx, uint64_t sig);

// ---- svgAnim 子域(editor_svganim.cpp)跨单元内部函数 ----
// SVG 导出基元(editor.cpp 定义; editorBuildSvgDocument 与帧差异轨道合成共用):
std::string svgNum(float v);
std::string svgHex(const uint8_t c[4]);
void svgPathBody(std::string& out, const std::vector<Layer::CurvePt>& a,
                 float cw, float ch, bool close, bool isRect);
// SVG 栈签名(editor.cpp 定义; svgAnimToFrameLayers 物化后重算未编辑基线用):
uint64_t svgStackSignature(EditorContext& ctx);
// SVG SMIL/CSS 动画帧物化与轨道合成(editor_svganim.cpp 定义):
bool svgAnimToFrameLayers(EditorContext& ctx);   // (#3054 S3) 轨道→帧图层(ensureEditorInitialized 调用)
std::string svgAnimRegenInSource(const EditorContext& ctx);   // (#3042 S3) 编辑轨道原位重生成(editorBuildSvgDocument 调用)
std::vector<svganim::Track> svgFrameDiffTracks(               // (#3055 S4/#3063 F2) 帧差异→SMIL 轨道
    EditorContext& ctx, std::set<Layer*>& frameHosts,
    std::map<Layer*, std::string>& hostAnimChild,
    std::map<Layer*, std::vector<svganim::Track>>* perHostTracks = nullptr);
void editorSvgAnimUnloadPlayTracks();   // (#3063 F2) 播放装载卸载(editorTogglePlayback 调用)
void editorSvgAnimLoadPlayTracks();     // (#3063 F2) 播放装载(editorTogglePlayback 调用)

} // namespace editor