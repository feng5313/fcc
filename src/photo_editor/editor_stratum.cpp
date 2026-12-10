// ============================================================================
// editor_stratum.cpp — (#15106/#15112 stratum + #2944 惰性页背景) 派生资源管线
// (refine2 §3项6 editor.cpp 域拆分第一阶段: stratum 子域自 editor.cpp 纯搬运)
//
// 对象层分层渲染: 每个 PDF 对象层的像素 = 插件 #bs<page>:<keepCsv> 渲染(该层未
// 偏离基线对象集, 画布尺寸透明底 PNG) → 与整页渲染逐像素同源; 偏离基线对象由
// 层自身数据路径渲染。背景恒残底(#bgrm=全部已分层对象集), 合成画面=残底∪Σ层
// =整页渲染(#15106严格一一对应 + #15108与看图一致)。
// 像素为派生资源(stratumRgba/stratumTex): 不序列化、切页释放、切回重请求。
// 公共符号声明在 editor.h, 跨单元内部函数声明在 editor_internal.h。
// ============================================================================
#include "crt_safe.h"          // fcc::wfopen/fileOpen(editorReadFileBytesUtf8)
#include "editor.h"
#include "editor_internal.h"   // 跨单元内部函数声明(去 static)
#include "editor_text.h"       // fccedit::textItemInkUnedited/bakeTextItems/TextItem
#include "editor_ui.h"         // editorTextRebakeLayer
#include "../viewer.h"         // viewer 场景失效通知(needsUpdate)
#include "../plugins/plugin_host.h" // PluginHost::makeEditProjectForPath
#include "../log.h"           // (refine3#3) LOGW: pageBg 线程装甲日志

#ifdef _WIN32
#include <windows.h>           // MultiByteToWideChar/CP_UTF8(editorReadFileBytesUtf8)
#endif

namespace editor {

// (refine3#3) 页背景请求线程体: 三处 std::thread 入口共用(editor_text_ui.cpp
// 会话背景同步 + editor_stratum.cpp 惰性背景两处)。顶层 try/catch 装甲 —
// std::thread lambda 逃逸异常 = terminate 全进程(参照 debug_server
// handleClient 装甲模式); 失败也必须完成 pageBgDone 握手: 收割方
// (pollPageBackground)单飞协议据此释放 pageBgReqPage, 不完成则背景同步
// 永久停摆; 空结果=收割端失败备忘语义(防重试风暴)。
void editorPageBgFetch(const std::string& req, EditorContext& ctx) {
    std::string out;
    try {
        char* res = PluginHost::instance().makeEditProjectForPath(req.c_str());
        if (res) { out = res; free(res); }
    } catch (const std::exception& e) {
        LOGW("[editor] pageBg 线程异常(已拦截): %s\n", e.what());
    } catch (...) {
        LOGW("[editor] pageBg 线程未知异常(已拦截): req=%s\n", req.c_str());
    }
    ctx.pageBgResult = out;                 // 先写
    ctx.pageBgDone.store(true);             // 后置(收割方据此读)
}

// (#15065) 主动发起惰性页背景渲染请求(页行点击无层页: "需要显示时才加载")。
// pollPageBackground 只自动请求当前显示页 — 无层页无法成为显示页(鸡生蛋),
// 页行点击时主动请求; 收割建层后由 ctx.pendingDisplayPage 完成显示页切换。
bool pageHasBackgroundLayer(const EditorContext& ctx, int page);   // 定义在后(惰性背景段)
void editorRequestPageBackground(EditorContext& ctx, int page) {
    if (page < 0 || page >= ctx.pdfSourcePages) return;
    if (ctx.pageBgReqPage >= 0) return;                  // 单飞被占: pendingDisplayPage 帧轮询兜底
    if (ctx.pageBgFailed.find(page) != ctx.pageBgFailed.end()) return;   // 失败备忘(防重试风暴)
    if (pageHasBackgroundLayer(ctx, page)) return;       // 背景层已在
    if (ctx.pdfEditSource.empty() || ctx.canvasW <= 0 || ctx.canvasH <= 0) return;
    std::string req;
    // (#15106 严格分层) 恒按残底删除集请求: 背景=整页−该页全部已分层对象;
    // 该页无可分层对象时才用 #bg 整页(无层可重复)。图层增量并入后 want 变化,
    // bgSyncAllPages/editorTextBgSync 自动改发 #bgrm 替换背景。
    std::vector<int> want = editorPageBgWant(page);
    if (!want.empty()) {
        std::string csv;
        for (size_t i = 0; i < want.size(); i++) {
            if (i) csv += ",";
            csv += std::to_string(want[i]);
        }
        req = ctx.pdfEditSource + "#bgrm" + std::to_string(page) + ":" + csv;
        ctx.pageBgReqRm = std::move(want);
    } else {
        req = ctx.pdfEditSource + "#bg" + std::to_string(page);
        ctx.pageBgReqRm.clear();
    }
    ctx.pageBgReqPage = page;
    ctx.pageBgReqTextless = !ctx.pageBgReqRm.empty();   // 残底版: 收割须替换既有背景层
    ctx.pageBgResult.clear();
    ctx.pageBgDone.store(false);
    ctx.pageBgThread = std::thread([req, &ctx]() {
        editorPageBgFetch(req, ctx);   // (refine3#3) 共用装甲线程体
    });
    dbgPrint("[editor] (#15065) 页行点击惰性背景请求: P%d\n", page + 1);
}

// (#14960 规则5·惰性资源) 非显示页图层不保留显示期 GPU/CPU 资源: 全页工程
// (PDF 72页=数百层)若每层都光栅化+上传, 逐帧 LRU 抖动会制造无界分配风暴。
// 释放后内容仍完整(pixels/curveAnchors/curveStyles 是数据源), 重新成为显示
// 页时由 uploadTexture/uploadMaskTexture/ensureLayer*VectorTexture 幂等重建。
void layerReleaseDisplayResources(Layer* l) {
    if (!l) return;
    auto* B = render::g_backend;
    if (B) {
        if (l->texHandle) { B->destroyTexture((render::TexHandle)l->texHandle); l->texHandle = 0; }
        if (l->maskTexHandle) { B->destroyTexture((render::TexHandle)l->maskTexHandle); l->maskTexHandle = 0; }
        // vectorTexHandle 由本层持有(保存口径RT), ensureLayerVectorTexture 重建
        if (l->vectorTexHandle) { B->destroyTexture((render::TexHandle)l->vectorTexHandle); l->vectorTexHandle = 0; }
    }
    // vectorDispTexHandle = #2878 进程级共享缓存弱引用 → 只断引用, 不销毁
    l->vectorDispTexHandle = 0; l->vectorDispTexW = 0; l->vectorDispTexH = 0;
    l->vectorDispSig = 0;
    l->vectorTexW = 0; l->vectorTexH = 0; l->vectorSig = 0;
    // eraseMask(CPU副本)由锚点重建; 清空后在飞异步回读按尺寸不符自动丢弃
    if (!l->eraseMask.empty()) std::vector<uint8_t>().swap(l->eraseMask);
    l->maskVecSig = 0;
    l->maskTexDirty = true;
    l->maskDirtyRectValid = false;
    l->texDirty = true;   // 再次显示时全量上传
    // (#15112 stratum) 分层渲染像素与纹理随页释放(派生数据, 切回由管线重请求)
    if (l->stratumTex) { B->destroyTexture((render::TexHandle)l->stratumTex); l->stratumTex = 0; }
    if (!l->stratumRgba.empty()) std::vector<uint8_t>().swap(l->stratumRgba);
    l->stratumTexDirty = false;
    // (#15112修) 像素不在位=内容签名失效 + 摘除已申请表条目 — 切回显示页时
    // editorStratumSync 重新入队(插件磁盘缓存按 keep 签名命中, 快路径);
    // 否则 applied==sig 恒跳过 → stratum 永不回填=该层未编辑文本消失。
    l->stratumContentSig = 0;
    // (#2983-R6) 派生集合同步复位(pristine/已载集/洞状态)
    std::vector<uint8_t>().swap(l->stratumPristine);
    std::vector<int>().swap(l->stratumKeepLoaded);
    l->stratumHoledSig = 0;
    l->stratumW = l->stratumH = 0;   // (#2983-R11) 渲染尺寸随释放复位
    editorCtx().stratumApplied.erase(l->histId);
}

// (#2944) 全层路径用完即弃: 备份/保存/预览合成等遍历全部图层的操作结束后,
// 释放非当前显示页图层刚建立的画布矢量RT与mask副本 → 静止驻留量=当前页层数,
// 与文档页数解耦(画布更大时同样成立); 重新成为显示页时按需幂等重建。
// (#15073/#15106/#15184) 多组同显: 释放范围=无显示意义(组隐藏或层不可见)的
// 非显示页(组显示的可见层所在页正在渲染/合成, 释放会造成逐帧"上传→释放"抖动)。
void releaseNonDisplayLayers(EditorContext& ctx) {
    if (!ctx.pageMode()) return;
    int rel = 0;
    for (auto& l : ctx.layers) {
        if (!l || layerOnDisplayPage(ctx, l.get()) ||
            (l->visible && groupOnDisplay(ctx, l.get()))) continue;
        layerReleaseDisplayResources(l.get());
        rel++;
    }
    if (rel > 0) dbgPrint("[editor] (#2944) 全层路径收尾: 释放%d层非显示资源\n", rel);
}

// ============================================================ (#2944) 惰性页背景
// 全页工程仅入口页即时渲染背景位图, 其余页显示时向插件请求渲染(透明底 bg,
// 仅非矢量内容)→解码建 "P{N+1} PDF 背景" 层。派生数据: 切走清 pixels(fcp
// 保存对空像素层自动跳过 → .fcc 不含惰性背景); 失败页备忘防重试风暴。
bool editorReadFileBytesUtf8(const std::string& path, std::vector<uint8_t>& out) {
    out.clear();
#ifdef _WIN32
    std::wstring w;
    w.resize((size_t)MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0) - 1);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, w.data(), (int)w.size() + 1);
    FILE* f = fcc::wfopen(w.c_str(), L"rb");
#else
    FILE* f = fcc::fileOpen(path.c_str(), "rb");
#endif
    if (!f) return false;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    fclose(f);
    return !out.empty();
}

// RGBA 双线性拉伸(透明底 bg 对齐画布; 与曲线层归一化口径一致)
static void resizeRgbaBilinear(const std::vector<uint8_t>& src, int sw, int sh,
                               std::vector<uint8_t>& dst, int dw, int dh) {
    dst.assign((size_t)dw * dh * 4, 0);
    for (int y = 0; y < dh; y++) {
        double fy = (dh <= 1) ? 0.0 : (double)y * (sh - 1) / (dh - 1);
        int y0 = (int)fy;
        int y1 = std::min(y0 + 1, sh - 1);
        double ty = fy - y0;
        for (int x = 0; x < dw; x++) {
            double fx = (dw <= 1) ? 0.0 : (double)x * (sw - 1) / (dw - 1);
            int x0 = (int)fx;
            int x1 = std::min(x0 + 1, sw - 1);
            double tx = fx - x0;
            for (int c = 0; c < 4; c++) {
                double v =
                    (1.0 - ty) * ((1.0 - tx) * (double)src[((size_t)y0 * sw + x0) * 4 + c] +
                                          tx * (double)src[((size_t)y0 * sw + x1) * 4 + c]) +
                    ty * ((1.0 - tx) * (double)src[((size_t)y1 * sw + x0) * 4 + c] +
                                tx * (double)src[((size_t)y1 * sw + x1) * 4 + c]);
                dst[((size_t)y * dw + x) * 4 + c] = (uint8_t)(v + 0.5);
            }
        }
    }
}

// 该页是否已有背景层: 惰性层(pageBgStratum, 含工程带入打标)须像素在位才算
// (空=pending, 触发惰性渲染补齐) — 仅名字匹配不算(bridge 提取的空壳槽层
// 名字恒匹配, 若不看像素会短路惰性请求 → 背景永不补齐)
// (#15040/D6) 名字匹配放宽为 name contains "PDF 背景"(页过滤 l->page==page
// 已先行): 显示序号 ordinal 命名后 P 前缀不再等于 page+1
bool pageHasBackgroundLayer(const EditorContext& ctx, int page) {
    for (const auto& l : ctx.layers) {
        if (!l || l->page != page) continue;
        if (l->pageBgStratum) return !l->pixels.empty();
        if (l->name.find("PDF 背景") != std::string::npos)
            return !l->pixels.empty();   // 工程带入层同样须像素在位
    }
    return false;
}

// 文档切换/重载: 取消在飞请求(线程 join)+清失败备忘(新文档页号语义重置)
void cancelPageBgRequest(EditorContext& ctx) {
    if (ctx.pageBgPrefetchThread.joinable()) {   // (#2952 D1) 预取线程收割
        ctx.pageBgPrefetchThread.join();
        ctx.pageBgPrefetchDone.store(false);
    }
    if (ctx.pageBgReqPage >= 0) {
        if (ctx.pageBgThread.joinable()) ctx.pageBgThread.join();
        ctx.pageBgReqPage = -1;
        ctx.pageBgReqTextless = false;   // (#2951) 在飞标记随请求作废
        ctx.pageBgReqRm.clear();         // (#2952) 在飞删除集随请求作废
        ctx.pageBgResult.clear();
        ctx.pageBgDone.store(false);
    }
    ctx.pageBgFailed.clear();
}

void pollPageBackground(EditorContext& ctx) {
    if (!ctx.pageMode()) return;
    // ---- 收割完成的请求(线程先写结果后置 done; 渲染循环仅上传显示页层 →
    // 非显示层清 pixels 无上传竞态) ----
    if (ctx.pageBgReqPage >= 0 && ctx.pageBgDone.load()) {
        if (ctx.pageBgThread.joinable()) ctx.pageBgThread.join();
        int page = ctx.pageBgReqPage;
        std::string png = std::move(ctx.pageBgResult);
        ctx.pageBgResult.clear();
        ctx.pageBgReqPage = -1;
        ctx.pageBgDone.store(false);
        bool textless = ctx.pageBgReqTextless;   // (#2951/#2952) 收割去文字版(#bgnt/#bgrm)
        ctx.pageBgReqTextless = false;
        std::vector<int> reqRm = std::move(ctx.pageBgReqRm);   // (#2952) 请求删除集
        ctx.pageBgReqRm.clear();
        uint64_t rmSig = 14695986419422450485ULL;
        for (int v : reqRm) { rmSig ^= (uint64_t)(unsigned)v; rmSig *= 1099511628211ULL; }
        if (png.empty()) {
            ctx.pageBgFailed.insert(page);   // 插件渲染失败 → 备忘防重试风暴
            if (textless) ctx.pageBgRmFailedSig[page] = rmSig;   // (#2952) 同集不再重试
            dbgPrint("[editor] (#2944) 惰性背景渲染失败: P%d\n", page + 1);
        } else if (ctx.canvasW <= 0 || ctx.canvasH <= 0 ||
                   (!textless && pageHasBackgroundLayer(ctx, page))) {
            // 画布失效 / 常规请求且该页已建层 → 丢弃(缓存目录 PNG 幂等复用)
        } else {
            std::vector<uint8_t> fdata;
            int lw = 0, lh = 0;
            std::vector<uint8_t> rgba;
            if (editorReadFileBytesUtf8(png, fdata) &&
                fcp::decodeLayerRGBA(fdata.data(), fdata.size(), lw, lh, rgba) &&
                lw > 0 && lh > 0) {
                // 复用已清空的旧惰性层(切走释放 pixels 后切回), 否则新建
                // (#15040/D6) 名字匹配放宽 contains(页过滤先行, ordinal 命名)
                Layer* reuse = nullptr;
                for (auto& l : ctx.layers) {
                    if (!l || l->page != page) continue;
                    bool isBg = l->pageBgStratum ||
                                (l->name.find("PDF 背景") != std::string::npos);
                    // (#2951) 去文字版请求: 既有背景层(像素非空)整体替换;
                    // 常规请求: 仅复用切走清空后的空惰性层
                    if (isBg && (textless || l->pixels.empty())) { reuse = l.get(); break; }
                }
                if (reuse) {
                    reuse->w = ctx.canvasW;
                    reuse->h = ctx.canvasH;
                    if (lw == ctx.canvasW && lh == ctx.canvasH) {
                        // 整体替换(assign: 覆盖既有内容并重分配, 去文字版生效的关键)
                        reuse->pixels.assign(rgba.begin(), rgba.end());
                    } else {
                        resizeRgbaBilinear(rgba, lw, lh, reuse->pixels, ctx.canvasW, ctx.canvasH);
                    }
                    reuse->texDirty = true;
                    reuse->dirtyRectValid = false;
                    reuse->markFullChange();
                    ctx.compositeDirty = true;
                    ctx.markSceneDirtyFull();
                    g_viewer.needsUpdate = true;
                    if (textless) ctx.pageBgRmApplied[page] = reqRm;   // (#2952) 删除集生效
                    dbgPrint("[editor] (#%s) %s背景回填: P%d %dx%d\n",
                             textless ? "2952" : "2944", textless ? "去文字" : "惰性",
                             page + 1, lw, lh);
                } else {
                    std::string nm = ctx.ensureUniqueName(
                        "P" + std::to_string(page + 1) + " PDF 背景", -1);
                    auto l = std::make_unique<Layer>(nm, ctx.canvasW, ctx.canvasH);
                    if (lw == ctx.canvasW && lh == ctx.canvasH)
                        std::memcpy(l->pixels.data(), rgba.data(), rgba.size());
                    else
                        resizeRgbaBilinear(rgba, lw, lh, l->pixels, ctx.canvasW, ctx.canvasH);
                    l->page = page;
                    l->pageBgStratum = true;
                    l->texDirty = true;
                    // (#15112) 插入页组最底: 残底=不透明白底, 全部对象层在其上
                    // (无该页组→按页序插到更大页号组之前)
                    int pos = (int)ctx.layers.size();
                    for (int i = 0; i < (int)ctx.layers.size(); i++) {
                        const Layer* ly = ctx.layers[i].get();
                        if (!ly || ly->page != page) continue;
                        pos = i;   // 组首
                        break;
                    }
                    if (pos == (int)ctx.layers.size())
                        for (int i = 0; i < (int)ctx.layers.size(); i++) {
                            const Layer* ly = ctx.layers[i].get();
                            if (ly && ly->page > page) { pos = i; break; }
                        }
                    // (#15099-5/#15109) 该页原有层若已全部选中(整页/区间选中在先)→
                    // 新建的派生背景层同样入选中集, 消除"页面选中但背景行未选中"遗漏
                    bool pageAllSel = false, pageHad = false;
                    for (int i = 0; i < (int)ctx.layers.size(); i++) {
                        const Layer* ly = ctx.layers[i].get();
                        if (!ly || ly->page != page) continue;
                        if (!pageHad) { pageHad = true; pageAllSel = true; }
                        if (!ctx.multiSelectIndices.count(i)) pageAllSel = false;
                    }
                    ctx.layers.insert(ctx.layers.begin() + pos, std::move(l));
                    if (ctx.activeLayerIdx >= pos) ctx.activeLayerIdx++;
                    {   // set 元素不可变 → 重建映射(idx>=pos 整体 +1)
                        std::set<int> nsel;
                        for (int idx : ctx.multiSelectIndices)
                            nsel.insert(idx >= pos ? idx + 1 : idx);
                        if (pageAllSel) nsel.insert(pos);   // 派生层继承整页选中
                        ctx.multiSelectIndices = std::move(nsel);
                    }
                    ctx.compositeDirty = true;
                    ctx.sceneValid = false;
                    ctx.markSceneDirtyFull();
                    g_viewer.needsUpdate = true;
                    if (textless) ctx.pageBgRmApplied[page] = reqRm;   // (#2952) 删除集生效
                    dbgPrint("[editor] (#2944) 惰性背景建层: P%d %dx%d @%d\n",
                             page + 1, lw, lh, pos);
                }
                // (#2952 D3/R4) 去文字版收割成功: 该页文本层 rebake — 烘焙集与
                // 新背景对齐(bgApplied 内过渡项停烘焙, 恒等式即时成立无残帧)
                if (textless) {
                    for (auto& ly : ctx.layers) {
                        if (!ly || !ly->isTextLayer || ly->page != page) continue;
                        if (!ly->textItems.empty()) editorTextRebakeLayer(ly.get());
                    }
                }
            } else {
                ctx.pageBgFailed.insert(page);   // PNG 解码失败 → 备忘
            }
        }
    }
    // ---- 当前显示页缺背景且无在飞请求/失败备忘 → 后台发起(单飞) ----
    if (ctx.pageBgReqPage < 0 && !ctx.pdfEditSource.empty() &&
        ctx.canvasW > 0 && ctx.canvasH > 0) {
        int dp = ctx.currentEditPage();
        // (#15106) 残底兜底: 显示页残底集与已生效背景不一致(结构钩子曾被单飞占用/
        // 增量图层并入后 want 变化) → 补发 #bgrm 替换, 背景恒=整页−已分层对象
        if (dp >= 0 && dp < ctx.pdfSourcePages) {
            auto itRes = ctx.pageBgResidual.find(dp);
            if (itRes != ctx.pageBgResidual.end() && !itRes->second.empty())
                editorTextBgSync(dp, itRes->second);
        }
        if (ctx.pageBgReqPage < 0 && dp >= 0 && dp < ctx.pdfSourcePages &&
            ctx.pageBgFailed.find(dp) == ctx.pageBgFailed.end() &&
            !pageHasBackgroundLayer(ctx, dp)) {
            // (#15106) 恒按该页残底删除集(缓存)请求; 该页无分层对象才整页 #bg
            std::string req;
            auto resIt = ctx.pageBgResidual.find(dp);
            if (resIt != ctx.pageBgResidual.end() && !resIt->second.empty()) {
                std::string csv;
                for (size_t i = 0; i < resIt->second.size(); i++) {
                    if (i) csv += ",";
                    csv += std::to_string(resIt->second[i]);
                }
                req = ctx.pdfEditSource + "#bgrm" + std::to_string(dp) + ":" + csv;
                ctx.pageBgReqRm = resIt->second;
            } else {
                req = ctx.pdfEditSource + "#bg" + std::to_string(dp);
                ctx.pageBgReqRm.clear();
            }
            ctx.pageBgReqPage = dp;
            ctx.pageBgReqTextless = !ctx.pageBgReqRm.empty();
            ctx.pageBgResult.clear();
            ctx.pageBgDone.store(false);
            ctx.pageBgThread = std::thread([req, &ctx]() {
                editorPageBgFetch(req, ctx);   // (refine3#3) 共用装甲线程体
            });
            dbgPrint("[editor] (#2944) 惰性背景请求: P%d\n", dp + 1);
        }
    }
}

uint64_t stratumKeepSig(const std::vector<int>& keep) {
    uint64_t sig = 14695986419422450485ULL;
    for (int v : keep) { sig ^= (uint64_t)(unsigned)v; sig *= 1099511628211ULL; }
    return sig;
}

// (#2983-R11) 编辑视图缩放档: 显示需求(画布×viewScale)超画布 → 量化档 M
// (256 步进, [画布长边, 8192]); viewScale≤1.05 → 0(画布档, 旧缓存兼容)。
// stratum 请求拼 "@M"(插件按 M 矢量重光栅化), 纹理按 M 尺寸 — 编辑模式
// 无极放大保持清晰(风主#15260)。sig 并入 M: 档变化=视为不新鲜=重请求。
static int editorStratumZoomM(const EditorContext& ctx) {
    if (ctx.viewScale <= 1.05f || ctx.canvasW <= 0 || ctx.canvasH <= 0) return 0;
    const int canv = std::max(ctx.canvasW, ctx.canvasH);
    int m = (int)((float)canv * ctx.viewScale + 255) / 256 * 256;
    if (m < canv) m = canv;
    if (m > 8192) m = 8192;
    return m;
}
uint64_t stratumKeepSigM(const std::vector<int>& keep, int M) {
    uint64_t sig = stratumKeepSig(keep);
    if (M > 0) sig ^= (uint64_t)M * 0x9E3779B97F4A7C15ULL;
    return sig;
}

// 单层的未偏离基线对象集(stratum keep): 层携带对象 − 已偏离基线对象。
//   文本项: !textItemInkUnedited → 剔除该项 srcRuns.objIndex(bake 画已编辑项);
//   图像/矢量层: 整体偏离(像素编辑/摆放/矢量签名) → 空(全层走数据渲染)。
void layerStratumKeep(const Layer& l, std::vector<int>& keep) {
    keep.clear();
    if (l.pageBgStratum) return;
    if (l.isTextLayer) {
        for (const auto& it : l.textItems) {
            if (!fccedit::textItemInkUnedited(it)) continue;   // (#2983-R8) 渲染墨迹口径
            for (const auto& r : it.srcRuns)
                if (r.objIndex >= 0) keep.push_back(r.objIndex);
        }
    } else if (l.pdfObjLayer) {
        bool deviated = false;
        if (l.pdfImage)
            deviated = l.pdfImgEdited ||
                       std::abs(l.offsetX - l.pdfImgBaseOffX) >= 0.5 ||
                       std::abs(l.offsetY - l.pdfImgBaseOffY) >= 0.5 ||
                       std::abs(l.scaleX - l.pdfImgBaseScaleX) >= 1e-4 ||
                       std::abs(l.scaleY - l.pdfImgBaseScaleY) >= 1e-4 ||
                       std::abs(l.rotation - l.pdfImgBaseRot) >= 1e-4;
        else if (l.isCurveLayer && l.isVectorLayer)
            deviated = layerVectorSignature(l) != l.pdfCurveBaseSig;
        if (!deviated)
            for (int v : l.pdfObjIdx)
                if (v >= 0) keep.push_back(v);
    }
    std::sort(keep.begin(), keep.end());
    keep.erase(std::unique(keep.begin(), keep.end()), keep.end());
}

// 该层参与分层渲染(载入自工程的 PDF 对象层/文本层; 派生背景槽层除外)
bool layerIsStratumTarget(const Layer& l) {
    return (l.pdfObjLayer || l.isTextLayer) && !l.pageBgStratum;
}

// (#15112修/#2983-R6) stratum 像素可用性: 原样在位(contentSig==当前keepSig且未挖洞),
// 或已按当前 keep sig 从 pristine 挖洞重建(子集容差: keep 收缩=编辑项剔除, 其旧墨
// 已挖除+新文本烘焙叠加, 其余未编辑项仍由逐位一致的分层像素承载)。不新鲜(在途/
// 已释放/失败/keep增集超容差) → 数据路径兜底(文本=全量烘焙), 内容恒可见无双叠。
bool layerStratumFresh(const Layer& l) {
    if (l.stratumContentSig == 0 || l.stratumRgba.empty()) return false;
    std::vector<int> keep;
    layerStratumKeep(l, keep);
    // (#2983-R13) 新鲜度=内容口径(keep 集 sig), M 档不参与: M 只是像素画质档,
    // 档变化(视图缩放/UI 布局稳定期/截屏渲染帧的 viewScale 跳变)期间旧档 stratum
    // 继续显示(放大采样略糊/缩小更清), 后台档升级收割后替换。旧实现把 M 并入
    // sig → 档抖动=不新鲜=全量 GDI 烘焙整层 → 文字字形在 PDFium↔GDI 间反复跳变
    // = 风主#15187 "编辑/拖动重影(双重渲染)"回归根因。
    const uint64_t sig = stratumKeepSig(keep);
    // holedSig==sig 优先: 已按当前 keep 从 pristine 重建(含撤销后 keep 回涨=还原无洞)
    if (l.stratumHoledSig == sig) return true;
    return sig == l.stratumContentSig;   // 原样在位(未挖洞)
}
// (#2983-R6/R8) 从 pristine 快照重建挖洞 stratum: 本层已编辑且旧对象在已载集中的项,
// 其**自身墨迹**清零(旧墨消失), 编辑项新文本由 bakeTextItems 叠加承载。每次 keep
// sig 变化全量重建 → 撤销项自动还原(不再被洞遮没), 无逐帧累积误差。
// (#2983-R8) 挖洞口径 = 该项原文的宿主墨迹掩码(3x3邻域), 而非原矩形框: 提取项
// bbox 在密集段落中相互交叠, 矩形挖洞会误伤相邻项笔画(半擦除=观感"文字大小异常
// 变化/渲染重影", 收割跳回=全层闪烁) — 掩码只清该项自己的墨。
static void stratumReholeFromPristine(Layer& l, EditorContext& ctx, uint64_t sig) {
    if (l.stratumPristine.size() != l.stratumRgba.size())
        l.stratumPristine = l.stratumRgba;
    l.stratumRgba = l.stratumPristine;
    // (#2983-R11) 挖洞坐标系=层 stratum 实际尺寸(@M 档=M 尺寸, 坐标归一化×M;
    // 掩码烘焙按同尺寸 → 墨迹掩码与像素坐标一致)
    const int W = l.stratumW > 0 ? l.stratumW : ctx.canvasW;
    const int H = l.stratumH > 0 ? l.stratumH : ctx.canvasH;
    if (W <= 0 || H <= 0) { l.stratumHoledSig = sig; l.stratumTexDirty = true; return; }
    static std::vector<uint8_t> s_holeMask;   // 复用(bakeTextItems 内部先 memset 清零)
    if (s_holeMask.size() != (size_t)W * H * 4)
        s_holeMask.assign((size_t)W * H * 4, 0);
    for (const auto& it : l.textItems) {
        if (it.srcRuns.empty() || fccedit::textItemInkUnedited(it)) continue;   // (#2983-R8) 墨迹口径
        bool inLoaded = false;
        for (const auto& r : it.srcRuns)
            if (std::find(l.stratumKeepLoaded.begin(), l.stratumKeepLoaded.end(),
                          r.objIndex) != l.stratumKeepLoaded.end()) { inLoaded = true; break; }
        if (!inLoaded) continue;   // 旧墨不在已载 stratum(本就不画): 无需洞
        // 该项原文墨迹掩码: 提取基线(原框/原文/原字号/原锚)烘焙一次
        {
            std::vector<fccedit::TextItem> tmp(1, it);
            tmp[0].x = it.srcX0; tmp[0].y = it.srcY0;
            tmp[0].w = it.srcW0; tmp[0].h = it.srcH0;
            tmp[0].text = it.baseText;        // 提取基线文本(=pristine 里的旧墨)
            tmp[0].originHash = 0;            // 强制烘焙(未编辑态会被 bakeTextItems 跳过)
            fccedit::bakeTextItems(tmp, s_holeMask.data(), W, H, nullptr);
        }
        const uint8_t* M = s_holeMask.data();
        int x0 = (int)(it.srcX0 * W) - 3;
        int y0 = (int)(it.srcY0 * H) - 3;
        int x1 = (int)std::ceil((it.srcX0 + it.srcW0) * W) + 3;
        int y1 = (int)std::ceil((it.srcY0 + it.srcH0) * H) + 3;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > W) x1 = W;
        if (y1 > H) y1 = H;
        for (int y = y0; y < y1; y++) {
            uint8_t* row = l.stratumRgba.data() + (size_t)y * W * 4;
            for (int x = x0; x < x1; x++) {
                bool ink = false;
                for (int dy = -1; dy <= 1 && !ink; dy++) {
                    const int yy = y + dy;
                    if (yy < 0 || yy >= H) continue;
                    for (int dx = -1; dx <= 1; dx++) {
                        const int xx = x + dx;
                        if (xx < 0 || xx >= W) continue;
                        if (M[((size_t)yy * W + xx) * 4 + 3] > 8) { ink = true; break; }
                    }
                }
                if (ink) std::memset(row + (size_t)x * 4, 0, 4);
            }
        }
    }
    l.stratumHoledSig = sig;
    l.stratumTexDirty = true;
}

// (#2983-R7) 子集容差挖洞(复用入口): 已载像素对象集 ⊇ 当前 keep → 从 pristine 重建
// 洞使旧 stratum 立即可用(编辑项由 bake 叠加), 免整层翻回宿主全量烘焙的闪烁/字号跳变。
// keep 增集超容差/无已载集/原样在位 → false(调用方走兜底)。成功即置脏并要求渲染帧。
// (#2983-R13) sig 参数=内容口径(stratumKeepSig, 无 M): 挖洞在当前档像素上进行
// (坐标 W/H=层 stratumW/H), 档变化不使挖洞失效。
bool stratumTrySubsetHole(Layer& l, EditorContext& ctx, uint64_t sig) {
    if (!l.isTextLayer || l.stratumContentSig == 0 || l.stratumRgba.empty() ||
        l.stratumHoledSig == sig || l.stratumKeepLoaded.empty()) return false;
    if (sig == l.stratumContentSig && l.stratumHoledSig == 0) return false;
    std::vector<int> keep;
    layerStratumKeep(l, keep);
    std::set<int> loaded(l.stratumKeepLoaded.begin(), l.stratumKeepLoaded.end());
    for (int v : keep)
        if (!loaded.count(v)) return false;   // 增集超容差: 须插件重渲染
    stratumReholeFromPristine(l, ctx, sig);
    dbgPrint("[editor] (#2983-R7) subset-hole %s keep=%zu loaded=%zu\n",
             l.name.c_str(), keep.size(), loaded.size());
    ctx.compositeDirty = true;
    ctx.markSceneDirtyFull();
    g_viewer.needsUpdate = true;
    return true;
}

// 图像/矢量层当前是否已整体偏离基线(→显示源切回数据渲染, stratum 不再绘制;
// 文本层项级叠加=stratum底+bake, 恒不替换)。与 layerStratumKeep 偏离口径一致。
bool layerStratumReplaced(const Layer& l) {
    if (l.isTextLayer) return false;
    if (l.pdfImage)
        return l.pdfImgEdited ||
               std::abs(l.offsetX - l.pdfImgBaseOffX) >= 0.5 ||
               std::abs(l.offsetY - l.pdfImgBaseOffY) >= 0.5 ||
               std::abs(l.scaleX - l.pdfImgBaseScaleX) >= 1e-4 ||
               std::abs(l.scaleY - l.pdfImgBaseScaleY) >= 1e-4 ||
               std::abs(l.rotation - l.pdfImgBaseRot) >= 1e-4;
    if (l.isCurveLayer && l.isVectorLayer)
        return layerVectorSignature(l) != l.pdfCurveBaseSig;
    return false;
}

// 页级对账(显示页∪多页同显可见页): keepSig 与已申请表不一致 → 入队。
// applied 入队即置(在飞视作已申请; 收割前 keep 再变则可再次入队覆盖队列项)。
static void editorStratumSyncPage(EditorContext& ctx, int page) {
    if (ctx.pdfEditSource.empty() || ctx.canvasW <= 0 || ctx.canvasH <= 0) return;
    for (auto& l : ctx.layers) {
        if (!l || !layerIsStratumTarget(*l)) continue;
        const int lp = l->page >= 0 ? l->page : ctx.pdfEditPage;
        if (lp != page) continue;
        if (!layerOnDisplayPage(ctx, l.get()) &&
            !(ctx.hasPageStructure() && l->visible && groupOnDisplay(ctx, l.get())))
            continue;   // 非显示页不可见/组隐藏层不请求(#14960 资源纪律)
        std::vector<int> keep;
        layerStratumKeep(*l, keep);
        // (#2983-R11) 当前视图需求档(M=0=画布档): sig 并入 M → 放大档变化即触发
        // 重请求(@M 矢量重光栅化), 编辑模式无极放大保持清晰
        // (#2983-R13) sigM 只用于 applied/failed 请求对账(含档); 新鲜度与挖洞
        // 均为内容口径 → 档变化不触发全量烘焙。
        const int M = ctx.stratumCurM;
        uint64_t sig = stratumKeepSigM(keep, M);
        // (#2983-R6/#R7) 子集容差挖洞重建(在 applied 检查前!): 已载像素覆盖当前 keep
        // → 从 pristine 重建洞, 旧 stratum 立即可用(编辑项烘焙叠加), 免整层翻回全量
        // 烘焙的闪烁/字号跳变; 撤销使 keep 回涨同样还原。
        stratumTrySubsetHole(*l, ctx, stratumKeepSig(keep));   // (#2983-R13) 内容口径
        auto it = ctx.stratumApplied.find(l->histId);
        if (it != ctx.stratumApplied.end() && it->second == sig) continue;
        if (ctx.stratumFailed.find(sig) != ctx.stratumFailed.end()) continue;
        ctx.stratumApplied[l->histId] = sig;
        bool dup = false;
        for (auto& q : ctx.stratumQueue)
            if (q.first == l->histId) { q.second = std::move(keep); dup = true; break; }
        if (!dup) ctx.stratumQueue.emplace_back(l->histId, std::move(keep));
    }
}

// 每帧轻量对账: 显示页 + 多页同显(visible 非显示页)
static void editorStratumFocusPrefetch(EditorContext& ctx);   // (#2983-R8) 定义在后
void editorStratumSync() {
    auto& ctx = editorCtx();
    if (!ctx.pageMode()) return;
    // (#2983-R13) 档位迟滞: 升档立即(更清晰), 降档需 target 显著低于当前档
    // (≤0.85×cur)才降 — 吸收相邻档抖动(布局稳定期/截屏渲染帧的 viewScale 跳变
    // 实测 1792↔2048↔画布 1.5s 内 8 次请求/收割风暴); M 已不参与新鲜度, 迟滞
    // 仅为省插件渲染与纹理重建。
    {
        const int target = editorStratumZoomM(ctx);
        const int cur = ctx.stratumCurM;
        if (target > cur) ctx.stratumCurM = target;
        else if (!(cur > 0 && target > (int)((float)cur * 0.85f)))
            ctx.stratumCurM = target;
    }
    int dp = ctx.currentEditPage();
    if (dp >= 0) editorStratumSyncPage(ctx, dp);
    for (auto& l : ctx.layers) {   // 多页同显: visible 的非显示页层所在页
        if (!l || !l->visible || !layerIsStratumTarget(*l)) continue;
        const int lp = l->page >= 0 ? l->page : ctx.pdfEditPage;
        if (lp != dp && lp >= 0) editorStratumSyncPage(ctx, lp);
    }
    editorStratumFocusPrefetch(ctx);
}

// (#2983-R8) 聚焦预取: 焦点项尚未编辑时, 后台预渲染"该项被剔除后的层 stratum"
// (与真实键击后的请求同 URL → 同插件磁盘缓存键, 结果丢弃只暖缓存)。首键击 keep
// 收缩 → sync 发同集请求即磁盘命中 → 收割毫秒级到达, 冷渲染 200~800ms 的
// 近似帧窗口(挖洞帧)缩到 1~2 帧。风主#15187 "全文本图层闪烁/重影"的冷收割根治。
namespace {
std::atomic<bool> s_pfBusy{false};
uint32_t s_pfHist = 0;
int s_pfItem = -1;
uint64_t s_pfSig = 0;
}
static void editorStratumFocusPrefetch(EditorContext& ctx) {
    const int fl = ctx.textParams.focusLayer, fi = ctx.textParams.focusItem;
    if (fl < 0 || fl >= (int)ctx.layers.size() || fi < 0) { s_pfSig = 0; return; }
    Layer* l = ctx.layers[fl].get();
    if (!l || !l->isTextLayer || fi >= (int)l->textItems.size() ||
        ctx.pdfEditSource.empty() || !l->visible) { s_pfSig = 0; return; }
    if (!layerOnDisplayPage(ctx, l)) return;   // 非显示页不预取(#14960 资源纪律)
    const fccedit::TextItem& it = l->textItems[fi];
    if (it.srcRuns.empty() || !fccedit::textItemInkUnedited(it)) return;  // 已编辑: 管线自会请求
    std::vector<int> keep;
    layerStratumKeep(*l, keep);
    std::set<int> rm;
    for (const auto& r : it.srcRuns)
        if (r.objIndex >= 0) rm.insert(r.objIndex);
    std::vector<int> kp;
    for (int v : keep)
        if (!rm.count(v)) kp.push_back(v);
    // (#2983-R13) 预取键与真实请求同构(含 @M 档): 旧预取恒画布档 — 放大视图下
    // 真实键击请求(@M) miss 预取缓存 → 冷渲染 200~800ms 窗口 = 挖洞瞬态重影暴露。
    const int pfM = ctx.stratumCurM;
    const uint64_t sig = stratumKeepSigM(kp, pfM);
    if (s_pfHist == l->histId && s_pfItem == fi && s_pfSig == sig) return;   // 该状态已预取
    if (s_pfBusy.load()) return;   // 预取在飞: 下帧重试
    const int page = l->page >= 0 ? l->page : ctx.pdfEditPage;
    if (page < 0) return;
    std::string csv;
    for (size_t i = 0; i < kp.size(); i++) {
        if (i) csv += ",";
        csv += std::to_string(kp[i]);
    }
    std::string req = ctx.pdfEditSource + "#bs" + std::to_string(page) + ":" + csv;
    if (pfM > 0) req += "@" + std::to_string(pfM);
    s_pfHist = l->histId; s_pfItem = fi; s_pfSig = sig;
    s_pfBusy.store(true);
    fcc::threads::spawn("editor/stratum-prefetch", [req = std::move(req)]() {
        // (refine3#3) 顶层异常装甲: 逃逸异常=terminate 全进程; s_pfBusy 任何
        // 路径都必须复位(漏置=聚焦预取永久卡死)
        try {
            char* res = PluginHost::instance().makeEditProjectForPath(req.c_str());
            if (res) free(res);
        } catch (const std::exception& e) {
            LOGW("[editor] stratum预取线程异常(已拦截): %s\n", e.what());
        } catch (...) {
            LOGW("[editor] stratum预取线程未知异常(已拦截)\n");
        }
        s_pfBusy.store(false);
    });   // #3115: 命名注册（插件渲染线程，卸载/退出前有界回收）
    dbgPrint("[editor] (#2983-R8) 聚焦预取 stratum: %s\n", csv.c_str());
}


// 换文档/退出编辑: 弃用管线立即复位(不等待在飞插件渲染)。
// (#2955) 旧版 join 等在飞单请求 — 插件 #bs 单次全文档解析+渲染可达数十秒,
// 退出=卡死根因。现改代际弃用: 已完成的立即 join, 在飞的 detach(worker
// 完成时比对代际, 已弃用则锁内丢弃结果不置 done; 结果互斥防 detach 后
// 与新 worker 并存期双写)。
void cancelStratumRequests() {
    auto& ctx = editorCtx();
    ctx.stratumEpoch.fetch_add(1);   // 弃用当前代际(在飞结果作废)
    if (ctx.stratumEntry) {
        if (ctx.stratumDone.load()) fcc::threads::joinBounded(ctx.stratumEntry, 1000);
        else {
            // 在飞：不等待（插件 #bs 全文档解析可达数十秒，旧版 join=退出卡死根因）。
            // #3115: 条目留在命名注册表 → 插件卸载/进程退出屏障统一有界回收，
            // 不再产生"无主线程在 DLL/已析构对象上继续执行"的悬垂。
            ctx.stratumEntry = nullptr;
        }
    }
    fcc::threads::pruneDone();   // #3115: 回收已完成条目（防弃用请求堆积）
    {
        std::lock_guard<std::mutex> lk(ctx.stratumResultMtx);
        ctx.stratumResult.clear();
    }
    ctx.stratumDone.store(false);
    ctx.stratumReqHist = 0;
    ctx.stratumReqKeep.clear();
    ctx.stratumReqM = 0;   // (#2983-R11)
    ctx.stratumCurM = 0;
    ctx.stratumQueue.clear();
    ctx.stratumFailed.clear();
    ctx.stratumApplied.clear();
}

// 每帧轮询: 收割(填 stratumRgba+纹理脏) + 单飞队列续跑。返回 true=有层像素更新
bool pollStratumRequests() {
    auto& ctx = editorCtx();
    bool changed = false;
    if (ctx.stratumReqHist > 0 && ctx.stratumDone.load()) {
        if (ctx.stratumEntry) {
            fcc::threads::joinBounded(ctx.stratumEntry, 1000);   // #3115: done已置 → 即时join
            ctx.stratumEntry = nullptr;
        }
        uint32_t hist = ctx.stratumReqHist;
        // (#2955) 结果互斥(detached 旧 worker 与新 worker 并存期防竞争)
        std::string png;
        {
            std::lock_guard<std::mutex> lk(ctx.stratumResultMtx);
            png = std::move(ctx.stratumResult);
            ctx.stratumResult.clear();
        }
        ctx.stratumReqHist = 0;
        ctx.stratumDone.store(false);
        Layer* l = nullptr;
        for (auto& ly : ctx.layers)
            if (ly && ly->histId == hist) { l = ly.get(); break; }
        if (!l || !layerIsStratumTarget(*l)) {
            // 层已删除/结构变化: 丢弃(下次 sync 按新 keepSig 对账)
        } else if (png.empty()) {
            dbgPrint("[editor] (#2983-R8诊断) stratum请求空结果: hist=%u keepN=%zu\n",
                     hist, ctx.stratumReqKeep.size());
            ctx.stratumFailed.insert(stratumKeepSigM(ctx.stratumReqKeep, ctx.stratumReqM));  // (#2983-R11)  // 同集不重试
        } else {
            std::vector<uint8_t> fdata;
            int lw = 0, lh = 0;
            std::vector<uint8_t> rgba;
            if (editorReadFileBytesUtf8(png, fdata) &&
                fcp::decodeLayerRGBA(fdata.data(), fdata.size(), lw, lh, rgba) &&
                lw > 0 && lh > 0) {
                // (#2983-R11) @M 档结果保持渲染尺寸(不缩到画布): 纹理按 M 尺寸
                // 创建, 渲染 MVP 仍按画布几何(UV 全图) → 放大视图采样清晰。
                if (ctx.stratumReqM > 0) {
                    l->stratumRgba.assign(rgba.begin(), rgba.end());
                    l->stratumW = lw;
                    l->stratumH = lh;
                } else if (lw == ctx.canvasW && lh == ctx.canvasH) {
                    l->stratumRgba.assign(rgba.begin(), rgba.end());
                    l->stratumW = l->stratumH = 0;
                } else {
                    // (#2983-R13) 画布档尺寸失配=插件渲染基准与画布不一致(如历史
                    // 缓存键不含基准命中旧口径), 重采样只是内容可见性兜底 — 变形
                    // 会静默错位, 必须留诊断痕迹(插件侧缓存键已并入渲染基准根治)。
                    dbgPrint("[editor] (#2983-R13) stratum尺寸失配: %dx%d → 画布%dx%d "
                             "(keep=%zu) 变形重采样兜底\n", lw, lh, ctx.canvasW,
                             ctx.canvasH, ctx.stratumReqKeep.size());
                    resizeRgbaBilinear(rgba, lw, lh, l->stratumRgba, ctx.canvasW, ctx.canvasH);
                    l->stratumW = l->stratumH = 0;
                }
                // (#15112修) 记录像素实际承载的 keep sig(新鲜度判定的数据源)
                // (#2983-R13) 内容口径(无 M): 像素档(stratumW/H)是画质属性, 收割
                // @M 档与画布档像素承载同一内容 → 新鲜度一致, 档升级静默替换。
                l->stratumContentSig = stratumKeepSig(ctx.stratumReqKeep);
                // (#2983-R8) pristine 保留策略: pristine=该层覆盖更全的原样渲染快照,
                // 供 keep 回涨(撤销/删尾部空白)时从快照逐位即时还原(免全量烘焙
                // 闪烁)。本次收割集 ⊇ 已载集 → 升级基准(pristine 作废, 下次挖洞
                // 从当前更全的精确渲染重取); 收割集为子集(键入收缩) → 保留旧快照。
                {
                    std::set<int> nw(ctx.stratumReqKeep.begin(), ctx.stratumReqKeep.end());
                    std::set<int> od(l->stratumKeepLoaded.begin(), l->stratumKeepLoaded.end());
                    bool nwCoversOd = true;
                    for (int v : od)
                        if (!nw.count(v)) { nwCoversOd = false; break; }
                    l->stratumHoledSig = 0;
                    if (l->stratumPristine.empty() || nwCoversOd) {
                        l->stratumKeepLoaded = ctx.stratumReqKeep;
                        std::vector<uint8_t>().swap(l->stratumPristine);
                    }
                }
                l->stratumTexDirty = true;
                ctx.compositeDirty = true;
                ctx.markSceneDirtyFull();
                g_viewer.needsUpdate = true;
                changed = true;
                // (#15112修) 文本层收割即 rebake: 不新鲜期烘焙的是全集(残底),
                // 新鲜后须停烘未编辑项(转由分层像素承载) — 否则收割帧起
                // stratum+全量烘焙双叠=文字变粗。rebake 谓词按新鲜度自动收敛。
                if (l->isTextLayer && !l->textItems.empty())
                    editorTextRebakeLayer(l);
                dbgPrint("[editor] (#15112) stratum收割: %dx%d → hist=%u\n", lw, lh, hist);
            } else {
                ctx.stratumFailed.insert(stratumKeepSigM(ctx.stratumReqKeep, ctx.stratumReqM));  // (#2983-R11)
            }
        }
    }
    if (ctx.stratumReqHist == 0 && !ctx.stratumQueue.empty() &&
        !ctx.pdfEditSource.empty()) {
        uint32_t hist = ctx.stratumQueue.front().first;
        std::vector<int> keep = std::move(ctx.stratumQueue.front().second);
        ctx.stratumQueue.erase(ctx.stratumQueue.begin());
        int page = -1;
        for (auto& ly : ctx.layers)
            if (ly && ly->histId == hist) {
                page = ly->page >= 0 ? ly->page : ctx.pdfEditPage;
                break;
            }
        if (page >= 0) {   // 层已消失 → 跳过该项
            std::string csv;
            for (size_t i = 0; i < keep.size(); i++) {
                if (i) csv += ",";
                csv += std::to_string(keep[i]);
            }
            std::string req = ctx.pdfEditSource + "#bs" + std::to_string(page) + ":" + csv;
            // (#2983-R11) 放大档矢量重光栅化: 用取队时的当前需求档(M 变化会经
            // sig 对账重新入队覆盖, 故此 M 即最新需求)
            const int reqM = ctx.stratumCurM;
            if (reqM > 0) req += "@" + std::to_string(reqM);
            ctx.stratumReqHist = hist;
            ctx.stratumReqKeep = std::move(keep);
            ctx.stratumReqM = reqM;
            ctx.stratumDone.store(false);
            // (#2955) 发起代际: worker 完成时锁内比对, 被 cancel 弃用则丢弃
            // 结果不置 done(detach 不等待插件渲染的退出安全语义)。
            uint64_t myEpoch = ctx.stratumEpoch.load();
            ctx.stratumEntry = fcc::threads::spawn("editor/stratum", [req, &ctx, myEpoch]() {
                // (refine3#3) 顶层异常装甲: 逃逸异常=terminate 全进程; 失败也必须
                // 完成 stratumDone 握手(空结果=收割端 stratumFailed 备忘语义)
                std::string out;
                try {
                    char* res = PluginHost::instance().makeEditProjectForPath(req.c_str());
                    if (res) { out = res; free(res); }
                } catch (const std::exception& e) {
                    LOGW("[editor] stratum 线程异常(已拦截): %s\n", e.what());
                } catch (...) {
                    LOGW("[editor] stratum 线程未知异常(已拦截): req=%s\n", req.c_str());
                }
                {
                    std::lock_guard<std::mutex> lk(ctx.stratumResultMtx);
                    if (ctx.stratumEpoch.load() == myEpoch) {   // 未被弃用
                        ctx.stratumResult = std::move(out);     // 先写
                        ctx.stratumDone.store(true);            // 后置(收割方据此读)
                    }
                    // 已弃用(退出/换文档): 结果丢弃
                }
            });
            dbgPrint("[editor] (#15112) stratum请求: P%d keep=%s%s\n", page + 1, csv.c_str(),
                     reqM > 0 ? (std::string("@") + std::to_string(reqM)).c_str() : "");  // (#2983-R11) M档
        }
    }
    return changed;
}

} // namespace editor