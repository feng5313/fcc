// ============================================================================
// editor_crypto.cpp — (#3038) 图层加密(#15382)面板动作实现
// (refine2 §3项6 editor.cpp 域拆分第一阶段: crypto 子域自 editor.cpp 纯搬运)
// 操作对象 = 当前选中图层集合。公共符号声明在 editor.h, 此处为定义。
// ============================================================================
#include "editor.h"
#include "editor_ui.h"        // notifyLayersChanged
#include "zip_reader.h"       // zipReadEntries/zipFindFile/zipExtractFile
#include "../fcp_crypto.h"    // (#3038) fcp::crypto 条目解密/会话/安全
#include "../fcp_format.h"    // fcp::decodeLayerRGBA/kAnimSeqEntry/WebpAnimFrameLocal
#include "../avif_codec.h"    // avifc::AnimFrame/seqDecodeCached/decodeAnimFrames
#include "../image_decoder.h" // readFileBytes
#include "../log.h"           // dbgPrint

#include <algorithm>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace editor {

// ============================================================================
// (#3038) 图层加密(#15382)面板动作 — 操作对象 = 当前选中图层集合
// 加密: 新建密钥槽(共享一条动画序列时整条序列条目一并加密); 解锁: 该槽密码
// 校验通过后解密补像素(数据仍受该槽保护, 保存重新按槽加密); 移除: 清槽标记。
// ============================================================================
namespace {
struct CryptoSeqCache {          // 序列条目一次解码多帧取用(避免逐层重解)
    std::vector<avifc::AnimFrame> frames;
    std::string name;
};

std::vector<Layer*> cryptoSelectedLayers(bool lockedOnly, bool unlockedOnly) {
    auto& ctx = editorCtx();
    std::vector<Layer*> out;
    for (int i : ctx.getSelectedIndices()) {
        if (i < 0 || i >= (int)ctx.layers.size() || !ctx.layers[i]) continue;
        Layer* l = ctx.layers[i].get();
        if (lockedOnly && !l->cryptoLocked) continue;
        if (unlockedOnly && (l->cryptoLocked || l->encSlot != 0)) continue;
        out.push_back(l);
    }
    return out;
}

// 锁定层解密补像素(fdata=工程字节, cache=序列缓存); false=解码/解密失败
bool cryptoFillOneLayer(const std::string& path, const std::vector<uint8_t>& fdata,
                        Layer* l, CryptoSeqCache& cache, std::string& err) {
    auto& ctx = editorCtx();
    if (!l || l->lazySrc.empty()) return false;
    auto entries = zipReadEntries(fdata.data(), fdata.size());
    int fi = zipFindFile(entries, l->lazySrc);
    if (fi < 0) { err = "工程条目不存在"; return false; }
    auto raw = zipExtractFile(fdata.data(), fdata.size(), entries[fi]);
    std::vector<uint8_t> plain;
    if (!fcp::crypto::plainEntryBytes(path, raw.data(), raw.size(), plain)) {
        err = "解密失败（需要密码）";
        return false;
    }
    const int cw = ctx.canvasW, ch = ctx.canvasH;
    if (l->isAnimationFrame) {
        if (cache.name != l->lazySrc) {
            cache.frames.clear();
            cache.name = l->lazySrc;
            if (!avifc::seqDecodeCached(plain.data(), plain.size(), cache.frames)) {
                std::vector<fcp::WebpAnimFrameLocal> wf;
                if (l->lazySrc == fcp::kAnimSeqEntry &&
                    fcp::decodeWebpAnimSequenceLocal(plain.data(), plain.size(), wf, 0)) {
                    cache.frames.resize(wf.size());
                    for (size_t wi = 0; wi < wf.size(); wi++) {
                        cache.frames[wi].rgba = std::move(wf[wi].rgba);
                        cache.frames[wi].w = wf[wi].w;
                        cache.frames[wi].h = wf[wi].h;
                        cache.frames[wi].durationSec = wf[wi].durationSec;
                    }
                } else {
                    std::string aerr;
                    if (avifc::decodeAnimFrames(plain.data(), plain.size(), cache.frames, &aerr))
                        avifc::seqCachePut(plain.data(), plain.size(), cache.frames);
                }
            }
        }
        int idx = l->frame;
        if (idx < 0 || idx >= (int)cache.frames.size()) { err = "动画帧解码失败"; return false; }
        auto& af = cache.frames[idx];
        std::fill(l->pixels.begin(), l->pixels.end(), 0);
        int copyW = std::min(af.w, cw), copyH = std::min(af.h, ch);
        for (int y = 0; y < copyH; y++)
            memcpy(l->pixels.data() + (size_t)y * cw * 4,
                   af.rgba.data() + (size_t)y * af.w * 4, (size_t)copyW * 4);
    } else {
        int lw = 0, lh = 0;
        std::vector<uint8_t> rgbaVec;
        int srcComp = 0;
        if (!fcp::decodeLayerRGBA(plain.data(), plain.size(), lw, lh, rgbaVec, &srcComp) ||
            lw <= 0 || lh <= 0) { err = "图层像素解码失败"; return false; }
        const uint8_t* rgba = rgbaVec.data();
        if (lw == cw && lh == ch) {
            memcpy(l->pixels.data(), rgba, (size_t)lw * lh * 4);
        } else {   // 条目尺寸≠画布: 按 offset 铺放(与载入口径一致)
            l->pixels.assign((size_t)cw * ch * 4, 0);
            const int ox = (int)l->offsetX, oy = (int)l->offsetY;
            int dstX0 = std::max(0, ox), dstY0 = std::max(0, oy);
            int dstX1 = std::min(cw, ox + lw), dstY1 = std::min(ch, oy + lh);
            int srcX0 = std::max(0, -ox), srcY0 = std::max(0, -oy);
            int cpW = dstX1 - dstX0, cpH = dstY1 - dstY0;
            for (int y = 0; y < cpH; y++)
                memcpy(l->pixels.data() + (size_t)(dstY0 + y) * cw * 4 + (size_t)dstX0 * 4,
                       rgba + (size_t)(srcY0 + y) * lw * 4 + (size_t)srcX0 * 4, (size_t)cpW * 4);
        }
    }
    l->cryptoLocked = false;
    l->lazySrc.clear();      // 像素已入内存: 保存按像素重建(再按槽加密)
    l->texDirty = true;
    return true;
}

// 未被任何图层引用的槽随移除动作清理(security.bin 槽表不残留)
void cryptoPruneUnusedSlots(const std::string& path) {
    fcp::crypto::DocSecurity sec;
    if (!fcp::crypto::getDocSecurity(path, sec)) return;
    std::set<int> used;
    for (auto& l : editorCtx().layers) if (l && l->encSlot > 0) used.insert(l->encSlot);
    std::vector<int> drop;
    for (auto& s : sec.slots) if (!used.count(s.id)) drop.push_back(s.id);
    for (int id : drop) fcp::crypto::removeSlotPassword(path, id);
}
}  // namespace

int editorCryptoEncryptSelected(const std::string& password, std::string& err) {
    auto& ctx = editorCtx();
    const std::string path = ctx.sourceImagePath;
    if (path.empty()) { err = "无工程文件"; return -1; }
    auto targets = cryptoSelectedLayers(false, true);
    if (targets.empty()) { err = "没有可加密的选中图层"; return -1; }
    int slot = -1;
    if (!fcp::crypto::setSlotPassword(path, -1, password, err, &slot)) return -1;
    bool animSeq = false;
    for (Layer* l : targets) { l->encSlot = slot; if (l->isAnimationFrame) animSeq = true; }
    ctx.backupDirty = true;   // 加密设定: 忽略只读门控直接置脏(保存按槽加密条目)
    dbgPrint("[editor] (#3038) 图层加密: slot=%d layers=%zu animSeq=%d\n",
             slot, targets.size(), (int)animSeq);
    return slot;
}

bool editorCryptoUnlockSelected(const std::string& password, std::string& err) {
    auto& ctx = editorCtx();
    const std::string path = ctx.sourceImagePath;
    if (path.empty()) { err = "无工程文件"; return false; }
    auto targets = cryptoSelectedLayers(true, false);
    if (targets.empty()) { err = "选中的图层未加密"; return false; }
    int slot = targets.front()->encSlot;
    if (!fcp::crypto::unlockPassword(path, password, slot, err)) return false;  // 同步派生≈0.3s
    auto fdata = readFileBytes(path);
    if (fdata.empty()) { err = "读取工程文件失败"; return false; }
    CryptoSeqCache cache;
    int done = 0;
    for (Layer* l : targets) {
        if (l->encSlot != slot) continue;      // 本次只处理该槽的层
        if (cryptoFillOneLayer(path, fdata, l, cache, err)) done++;
    }
    if (!done) { if (err.empty()) err = "解锁失败（像素解密未成功）"; return false; }
    ctx.compositeDirty = true;
    notifyLayersChanged();
    dbgPrint("[editor] (#3038) 图层解锁: slot=%d layers=%d\n", slot, done);
    return true;
}

bool editorCryptoRemoveSelected(std::string& err) {
    auto& ctx = editorCtx();
    const std::string path = ctx.sourceImagePath;
    if (path.empty()) { err = "无工程文件"; return false; }
    auto targets = cryptoSelectedLayers(false, false);
    if (targets.empty()) { err = "没有选中图层"; return false; }
    std::vector<uint8_t> fdata;
    CryptoSeqCache cache;
    for (Layer* l : targets) {
        if (l->cryptoLocked) {   // 锁定层先解出像素(该槽密钥须已在会话)
            if (!fcp::crypto::isSlotUnlocked(path, l->encSlot)) {
                err = "需要先解锁（输入密码）";
                return false;
            }
            if (fdata.empty()) fdata = readFileBytes(path);
            if (fdata.empty()) { err = "读取工程文件失败"; return false; }
            if (!cryptoFillOneLayer(path, fdata, l, cache, err)) return false;
        }
        l->encSlot = 0;
    }
    cryptoPruneUnusedSlots(path);
    ctx.backupDirty = true;      // 槽表变更须落盘(security.bin随保存重写)
    ctx.compositeDirty = true;
    dbgPrint("[editor] (#3038) 移除图层加密: layers=%zu\n", targets.size());
    return true;
}

// 选中集合的加密状态摘要(面板显示/按钮可用性): 
// 0=无选中/全未加密, 1=有未加密层, 2=有锁定层, 3=两者都有
int editorCryptoSelectionState() {
    auto targets = cryptoSelectedLayers(false, false);
    bool anyPlain = false, anyLocked = false;
    for (Layer* l : targets) {
        if (l->cryptoLocked) anyLocked = true;
        else if (l->encSlot > 0) {}   // 已加密且已解锁
        else anyPlain = true;
    }
    if (anyLocked && anyPlain) return 3;
    if (anyLocked) return 2;
    if (anyPlain) return 1;
    return 0;
}

} // namespace editor