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
// stratum 分层渲染管线(#15106/#15112): keep 集签名/新鲜度/挖洞谓词。
uint64_t stratumKeepSig(const std::vector<int>& keep);
uint64_t stratumKeepSigM(const std::vector<int>& keep, int M);
void layerStratumKeep(const Layer& l, std::vector<int>& keep);
bool layerIsStratumTarget(const Layer& l);
bool layerStratumFresh(const Layer& l);
bool layerStratumReplaced(const Layer& l);
// 子集容差挖洞: editorTextBakeApplied(text 子域)与 editorStratumSyncPage 共用。
bool stratumTrySubsetHole(Layer& l, EditorContext& ctx, uint64_t sig);

} // namespace editor