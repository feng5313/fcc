// ============================================================================
// fcp_format.cpp — FCP 图片格式读写实现
//
// 依赖: libavif(AV1图层编码, AVIF优先), libwebp(回退+旧格式解码),
//       stb_image (PNG decode, zlib), zip_reader.h (ZIP 解析)
// 图层编码策略: >64x64 AVIF有损(q95+alpha), ≤64x64 AVIF无损;
// libavif失败自动回退WebP; 动画帧图层打包单个AVIF序列(跨帧压缩)
// ============================================================================
#include "fcp_format.h"
#include "fcp_crypto.h"   // (#3038) 条目级解密/加密(会话+security.bin)
#include "zip_reader.h"
#include "stb_image.h"
#include "avif_codec.h"
#include "fx_cpu.h"     // (#2790) 无GPU合成: CPU效果链 + 调色范围并集光栅化
#include "file_write_guard.h"  // (#3058) 后台元数据落盘纳入退出写守卫(FileWriteGuard)
#include "log.h"
#include "mmap_file.h"  // MappedFile 20G大文件零拷贝
#include "compat.h"     // P7: kFcpFormatVersion / stackXmlFccVersion / fcpReadOnly
#include "svg_anim.h"   // (#3067 F5) svganim::parseNums(帧样条keySplines解析)
#include <nlohmann/json.hpp>  // 元数据 manifest.json 序列化/解析

// libwebp
#include "webp/encode.h"
#include "webp/decode.h"
#include "webp/demux.h"   // anim.webp 序列解码(WebPAnimDecoder)
#include "webp/mux.h"     // anim.webp 序列编码(WebPAnimEncoder)

#include <algorithm>
#include <array>              // (#3075) attachVectorFrameAnimTracks 仿射帧表
#include <atomic>   // (#3045) 解析代数令牌 s_fcpParseGen
#include <chrono>            // (#3058) 元数据overlay后台落盘去抖/退避计时
#include <cmath>             // (#3075) attach 仿射/角度数学
#include <condition_variable>// (#3058) overlay写请求唤醒flush线程
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>               // (#3075) attach 素材分组(继承链→帧层表)
#include <mutex>
#include <thread>            // (#3058) 元数据后台落盘线程
#include <unordered_map>    // 图层缓存(#2746): path → 原始像素+参数数值
#include <set>              // (#2974) 帧组表/帧元数据组首层去重
#include <unordered_set>    // (#2790) 调色范围链接引用层id集合
#include <memory>           // shared_ptr缓存句柄(渲染侧零拷贝读取)
#include <filesystem>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// avif硬件管线(avifhw::)在webm插件内 — 主体经 avifc:: 门面
// (avif_codec.h) 转发, 此处不再直接包含 avif_hw_mf.h
#endif

namespace fs = std::filesystem;

namespace fcp {

// ============================================================================
// (#3038) ZIP条目明文提取: FCE加密负载经会话解密; 明文条目原样透传。
// 无密钥/认证失败 → false(调用方按"锁定条目"处理或整体失败)。
// ============================================================================
static bool extractPlainEntry(const uint8_t* data, size_t size,
                              const std::vector<ZipFileEntry>& entries, int idx,
                              const std::string& keyPath,
                              std::vector<uint8_t>& outPlain) {
    auto raw = zipExtractFile(data, size, entries[idx]);
    return fcp::crypto::plainEntryBytes(keyPath, raw.data(), raw.size(), outPlain);
}

// ============================================================================
// (#3058) .fcc容器元数据「内存overlay + 后台异步落盘」状态(落盘实现见后文
// writeFcpZipEntries之后; 架构说明同那里)。声明置前供loadFcpMetadata/
// saveFcpFile等先序路径使用。
// ============================================================================

// .fcc路径级写互斥注册表: 本文件写路径 + 编辑器整文件重写(editor.cpp
// writeZipFile)共用, 防后台原位/追加写与整文件重写交错撕裂文件。
// (故意泄漏不析构: 落盘线程detach, 静态析构序不可靠)
static std::mutex& s_fcpWmRegMtx = *new std::mutex();
static std::unordered_map<std::string, std::shared_ptr<std::mutex>>& s_fcpWriteMtxs =
    *new std::unordered_map<std::string, std::shared_ptr<std::mutex>>();

// 待落盘元数据(内存权威副本; gen防flush成功清场吞掉并发新写入)
struct FcpPendingMeta {
    std::string meta;      // ".fcc.json"待写文本(""=删除条目)
    std::string history;   // ".fcc.history.json"待写文本(""=删除条目)
    bool hasMeta = false;
    bool hasHistory = false;
    uint64_t metaGen = 0;
    uint64_t histGen = 0;
    int failCount = 0;     // 连续失败(退避基准)
    std::chrono::steady_clock::time_point nextTry{};
};
static std::mutex& s_metaOvMtx = *new std::mutex();
static std::condition_variable& s_metaOvCv = *new std::condition_variable();
static std::unordered_map<std::string, FcpPendingMeta>& s_metaOverlay =
    *new std::unordered_map<std::string, FcpPendingMeta>();

// ============================================================================
// CRC32 (与 editor.cpp computeCRC32 一致)
// ============================================================================
uint32_t fcpCrc32(const uint8_t* data, size_t len) {
    static uint32_t table[256];
    static bool init = false;
    static std::once_flag once;
    std::call_once(once, [] {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320 ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    });
    (void)init;
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < len; i++)
        crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFF;
}

// ============================================================================
// 用户元数据 manifest 序列化/解析 (metadata/manifest.json + metadata/data/N)
// manifest格式: {"version":1,"items":[{"name":"...","type":"text|binary|audio",
//              "file":"data/<id>","size":N[,"frame":N][,"id":N][,"frame_layer":N]},
//              ...]}
//   file相对metadata/目录, 不限个数不限长度; A1(#2859): file=data/<稳定id>
//   (旧档data/N=N即条目序, 解析时按序补id → 命名连续不漂移)
//   frame: 缺省/-1=文件级; >=0=动画帧专属(帧序=fcc_anim_idx)
//   frame_layer: A3(#2859) 帧级条目归属帧图层histId(稳定身份, 插帧/重排
//   不漂移; 0/缺失=未声明, 消费端走frame序号)
// 注: 所有条目ZIP STORED写入(fcpWriteZipFile固定STORED, 元数据不压缩)
// ============================================================================
void FcpMetadataItem::serializeManifest(const std::vector<FcpMetadataItem>& items, std::string& outJson) {
    nlohmann::json root;
    root["version"] = compat::kFcpManifestVersion;   // P7: 单一定义点(读端校验)
    nlohmann::json arr = nlohmann::json::array();
    for (size_t i = 0; i < items.size(); i++) {
        const auto& it = items[i];
        nlohmann::json e;
        e["name"] = it.name;
        e["type"] = it.type.empty() ? "text" : it.type;
        // A1: file=data/<稳定id> — 自包含引用(旧版读者按file值定位不受影响)
        e["file"] = "data/" + std::to_string(it.id >= 0 ? it.id : (int)i);
        e["size"] = it.data.size();                // 记录大小(校验/展示用)
        if (it.frame >= 0) e["frame"] = it.frame;  // 帧级条目标记(缺省=文件级)
        e["id"] = it.id >= 0 ? it.id : (int)i;     // 稳定条目id(旧版读者忽略)
        if (it.frameLayer > 0) e["frame_layer"] = it.frameLayer;  // A3: 帧图层histId
        arr.push_back(std::move(e));
    }
    root["items"] = std::move(arr);
    outJson = root.dump();
}

// (#15387) 内嵌启动脚本条目判定(声明见 fcp_format.h)。
// 精确名匹配"startup.lua"(不分大小写): 避免任意 .lua 附件被隐式执行。
bool FcpMetadataItem::isStartupScript() const {
    if (!isText() || frame >= 0) return false;
    if (name.size() != 11) return false;
    for (size_t i = 0; i < 11; i++) {
        char a = name[i], b = "startup.lua"[i];
        if (a >= 'A' && a <= 'Z') a += 32;
        if (a != b) return false;
    }
    return true;
}

// 从ZIP条目解析元数据条目(零像素解码): 读manifest + 各data文件 → items
// 返回true=成功解析(可能0条目), false=非fcp/无manifest/解析失败
static bool parseMetadataItemsFromZip(const uint8_t* data, size_t size,
                                       const std::vector<ZipFileEntry>& entries,
                                       std::vector<FcpMetadataItem>& outItems,
                                       const std::string& keyPath = std::string()) {
    outItems.clear();
    int miIdx = zipFindFile(entries, "metadata/manifest.json");
    if (miIdx < 0) return false;                       // 无manifest = 无用户元数据(旧fcp兼容)
    // (#3038) manifest本身可能FCE加密(全加密档): 解密失败=无法解析(数据保留)
    std::vector<uint8_t> mbPlain;
    if (!extractPlainEntry(data, size, entries, miIdx, keyPath, mbPlain)) return false;
    const std::vector<uint8_t>& mb = mbPlain;
    if (mb.empty()) return false;                      // manifest为空视为无(容错)
    nlohmann::json root;
    try { root = nlohmann::json::parse(mb.begin(), mb.end()); } catch (...) { return false; }
    if (!root.is_object() || !root.contains("items") || !root["items"].is_array()) return false;
    // P7: manifest 版本守卫——高于本版支持的清单结构 → 告警跳过条目解析
    // (条目数据原样留在ZIP内不破坏; 低版本清单=当前结构直接解析)
    {
        int mv = root.value("version", 0);
        if (mv > compat::kFcpManifestVersion) {
            dbgPrint("[fcp] 警告: metadata manifest version=%d 高于本版支持 %d, "
                     "跳过用户元数据条目解析(数据保留在文件内)\n",
                     mv, compat::kFcpManifestVersion);
            return false;
        }
    }
    const auto& arr = root["items"];
    int maxId = -1;   // A1: 解析后为缺失id的条目补号(=max+1递增)
    for (const auto& e : arr) {
        if (!e.is_object()) continue;
        FcpMetadataItem it;
        it.name = e.value("name", "");
        it.type = e.value("type", "text");             // 缺省按文本处理(容错)
        std::string file = e.value("file", "");       // 相对metadata/目录的路径(如data/0)
        if (file.empty()) continue;                    // 无数据文件引用则跳过该条目(容错)
        std::string zipName = "metadata/" + file;     // 完整ZIP条目名(metadata/data/N)
        int di = zipFindFile(entries, zipName);       // 精确匹配数据文件条目名(zipFindFile==比较)
        if (di < 0) continue;                          // data文件缺失跳过该条目(容错不整体失败)
        // (#3038) 条目数据FCE加密时经会话解密; 无密钥跳过该条目(数据保留文件内)
        std::vector<uint8_t> dbPlain;
        if (!extractPlainEntry(data, size, entries, di, keyPath, dbPlain)) continue;
        it.data = std::move(dbPlain);                  // 不限长度(受ZIP单条目4GB上限约束)
        it.frame = e.value("frame", -1);               // 帧级归属(缺省-1=文件级)
        it.id = e.value("id", -1);                     // A1: 稳定条目id(旧档缺失)
        it.frameLayer = e.value("frame_layer", 0);     // A3: 帧图层histId(缺省0=未声明)
        if (it.id > maxId) maxId = it.id;
        outItems.push_back(std::move(it));             // 保持manifest顺序(与编辑器添加顺序一致)
    }
    // A1: 旧档(无id)按条目序补0..N-1 — 与旧data/N命名连续(重存不改名);
    // 混合档(部分有id)缺失者取max+1递增
    for (size_t i = 0; i < outItems.size(); ++i) {
        if (outItems[i].id < 0)
            outItems[i].id = ++maxId >= 0 ? maxId : (int)i;   // maxId=-1时首号=0
    }
    return true;                                        // 成功解析(items可能为空=显式无元数据)
}


// ============================================================================
// WebP 编码: 有损 + alpha + exact (回退路径 & 旧格式兼容)
// ============================================================================
std::vector<uint8_t> encodeWebpRGBA(const uint8_t* rgba, int w, int h, float quality) {
    std::vector<uint8_t> out;
    if (!rgba || w <= 0 || h <= 0) return out;

    WebPConfig config;
    if (!WebPConfigPreset(&config, WEBP_PRESET_PHOTO, quality)) return out;
    config.exact = 1; // 保留完全透明像素的RGB值（fcc mask/擦除语义需要）

    WebPPicture pic;
    if (!WebPPictureInit(&pic)) return out;
    pic.use_argb = 1;
    pic.width = w;
    pic.height = h;
    if (!WebPPictureAlloc(&pic)) return out;
    if (!WebPPictureImportRGBA(&pic, rgba, w * 4)) {
        WebPPictureFree(&pic);
        return out;
    }

    WebPMemoryWriter writer;
    WebPMemoryWriterInit(&writer);
    pic.writer = WebPMemoryWrite;
    pic.custom_ptr = &writer;

    bool ok = WebPEncode(&config, &pic);
    WebPPictureFree(&pic);
    if (ok && writer.size > 0) {
        out.assign(writer.mem, writer.mem + writer.size);
    }
    WebPMemoryWriterClear(&writer);
    return out;
}

// WebP 无损编码 (≤64x64 小图层: 无损且通常比有损更小)
static std::vector<uint8_t> encodeWebpLosslessRGBA(const uint8_t* rgba, int w, int h) {
    std::vector<uint8_t> out;
    if (!rgba || w <= 0 || h <= 0) return out;
    WebPConfig config;
    if (!WebPConfigPreset(&config, WEBP_PRESET_DEFAULT, 90.f)) return out;
    config.lossless = 1;
    config.exact = 1;

    WebPPicture pic;
    if (!WebPPictureInit(&pic)) return out;
    pic.use_argb = 1;
    pic.width = w;
    pic.height = h;
    if (!WebPPictureAlloc(&pic)) return out;
    if (!WebPPictureImportRGBA(&pic, rgba, w * 4)) {
        WebPPictureFree(&pic);
        return out;
    }
    WebPMemoryWriter writer;
    WebPMemoryWriterInit(&writer);
    pic.writer = WebPMemoryWrite;
    pic.custom_ptr = &writer;
    bool ok = WebPEncode(&config, &pic);
    WebPPictureFree(&pic);
    if (ok && writer.size > 0)
        out.assign(writer.mem, writer.mem + writer.size);
    WebPMemoryWriterClear(&writer);
    return out;
}

// ============================================================================
// WebP 动画序列编码 (anim entry 专用, 有损 q95 + exact 保alpha)
// 失败返回空 → 调用方回退 AVIF 序列(data/anim.avif)
// 注意: libwebp OptimizeSingleFrame 在 out_frame_count==1(如全同帧合并)时
// 会把动画降级为静态WebP(裸VP8, 无VP8X/ANIM) — fcp动画语义(anim_idx逐帧
// 寻址)要求序列条目必须是动画容器 → 检测无ANIM时手工包装单帧动画。
// ============================================================================
static std::vector<uint8_t> wrapAsAnimWebp(std::vector<uint8_t> staticWebp,
                                           int w, int h, uint32_t durMs) {
    // 静态webp(裸VP8/VP8L或带ALPH) → VP8X+ANIM+ANMF(整帧图)
    const uint8_t* src = staticWebp.data();
    size_t srcSize = staticWebp.size();
    if (srcSize <= 12) return {};
    std::vector<uint8_t> imgPayload(src + 12, src + srcSize);
    uint32_t canW = (uint32_t)(w - 1), canH = (uint32_t)(h - 1);
    if (durMs == 0) durMs = 100;
    uint32_t anmfPayload = 16 + (uint32_t)imgPayload.size();
    uint32_t riffPayload = 4 + 18 + 14 + (8 + anmfPayload);
    std::vector<uint8_t> anim;
    anim.reserve(8 + riffPayload);
    auto w32 = [&](uint32_t v) {
        anim.push_back((uint8_t)(v & 0xFF));
        anim.push_back((uint8_t)((v >> 8) & 0xFF));
        anim.push_back((uint8_t)((v >> 16) & 0xFF));
        anim.push_back((uint8_t)((v >> 24) & 0xFF));
    };
    auto chunk = [&](const char* cc, const uint8_t* payload, uint32_t psz) {
        anim.insert(anim.end(), cc, cc + 4);
        w32(psz);
        anim.insert(anim.end(), payload, payload + psz);
        if (psz & 1) anim.push_back(0);
    };
    anim.insert(anim.end(), {'R','I','F','F'});
    w32(riffPayload);
    anim.insert(anim.end(), {'W','E','B','P'});
    {
        uint8_t vp8x[10] = {};
        vp8x[0] = 0x02; // ANIMATION flag
        vp8x[4] = (uint8_t)(canW & 0xFF);
        vp8x[5] = (uint8_t)((canW >> 8) & 0xFF);
        vp8x[6] = (uint8_t)((canW >> 16) & 0xFF);
        vp8x[7] = (uint8_t)(canH & 0xFF);
        vp8x[8] = (uint8_t)((canH >> 8) & 0xFF);
        vp8x[9] = (uint8_t)((canH >> 16) & 0xFF);
        chunk("VP8X", vp8x, 10);
    }
    {
        uint8_t animChunk[6] = {}; // bgcolor=0, loop=0(无限)
        chunk("ANIM", animChunk, 6);
    }
    {
        std::vector<uint8_t> anmf;
        anmf.reserve(anmfPayload);
        for (int k = 0; k < 6; k++) anmf.push_back(0); // Frame X/Y = 0
        uint32_t fw = (uint32_t)(w - 1), fh = (uint32_t)(h - 1);
        anmf.push_back((uint8_t)(fw & 0xFF));
        anmf.push_back((uint8_t)((fw >> 8) & 0xFF));
        anmf.push_back((uint8_t)((fw >> 16) & 0xFF));
        anmf.push_back((uint8_t)(fh & 0xFF));
        anmf.push_back((uint8_t)((fh >> 8) & 0xFF));
        anmf.push_back((uint8_t)((fh >> 16) & 0xFF));
        anmf.push_back((uint8_t)(durMs & 0xFF));
        anmf.push_back((uint8_t)((durMs >> 8) & 0xFF));
        anmf.push_back((uint8_t)((durMs >> 16) & 0xFF));
        anmf.push_back(0); // flags: no blending, no dispose
        anmf.insert(anmf.end(), imgPayload.begin(), imgPayload.end());
        chunk("ANMF", anmf.data(), (uint32_t)anmf.size());
    }
    return anim;
}

static std::vector<uint8_t> encodeWebpAnimSequence(
        const std::vector<const uint8_t*>& frames,
        const std::vector<double>& durs, int w, int h, float quality) {
    std::vector<uint8_t> out;
    if (frames.empty() || frames.size() != durs.size() || w <= 0 || h <= 0)
        return out;
    WebPAnimEncoderOptions encOptions;
    if (!WebPAnimEncoderOptionsInit(&encOptions)) return out;
    encOptions.minimize_size = 0;   // 速度优先(默认)
    WebPAnimEncoder* enc = WebPAnimEncoderNew(w, h, &encOptions);
    if (!enc) return out;

    int timestampMs = 0;
    bool ok = true;
    for (size_t i = 0; i < frames.size() && ok; i++) {
        WebPConfig config;
        if (!WebPConfigPreset(&config, WEBP_PRESET_PHOTO, quality)) { ok = false; break; }
        config.exact = 1; // 保alpha语义(fcc mask/擦除)
        WebPPicture pic;
        if (!WebPPictureInit(&pic)) { ok = false; break; }
        pic.use_argb = 1;
        pic.width = w;
        pic.height = h;
        if (!WebPPictureAlloc(&pic)) { ok = false; break; }
        if (!WebPPictureImportRGBA(&pic, frames[i], w * 4)) {
            WebPPictureFree(&pic);
            ok = false;
            break;
        }
        if (!WebPAnimEncoderAdd(enc, &pic, timestampMs, &config)) ok = false;
        WebPPictureFree(&pic);
        timestampMs += (int)(durs[i] * 1000.0 + 0.5);
    }
    if (ok && !WebPAnimEncoderAdd(enc, nullptr, timestampMs, nullptr)) ok = false;

    WebPData data;
    WebPDataInit(&data);
    if (ok) ok = WebPAnimEncoderAssemble(enc, &data);
    WebPAnimEncoderDelete(enc);
    if (ok && data.size > 0)
        out.assign(data.bytes, data.bytes + data.size);
    WebPDataClear(&data);

    // 帧数守恒校验: libwebp 对连续相同帧会合并(延长上帧时长)且
    // out_frame_count==1 时 OptimizeSingleFrame 降级静态webp — fcp动画
    // 序列条目要求 anim_idx 与帧 1:1 寻址, 帧数缩水=语义破坏。
    // → 数ANMF chunk, 不等于输入帧数则判失败(调用方回退AVIF序列)
    if (ok && !out.empty()) {
        size_t anmfCount = 0;
        bool hasAnimChunk = false;
        if (out.size() > 12 + 8) {
            size_t off = 12;
            while (off + 8 <= out.size()) {
                uint32_t csz = (uint32_t)out[off+4] | ((uint32_t)out[off+5] << 8) |
                               ((uint32_t)out[off+6] << 16) | ((uint32_t)out[off+7] << 24);
                if (memcmp(out.data() + off, "ANMF", 4) == 0) anmfCount++;
                if (memcmp(out.data() + off, "ANIM", 4) == 0) hasAnimChunk = true;
                off += 8 + csz + (csz & 1);
            }
        }
        if (!hasAnimChunk) {
            // 静态降级(裸VP8/VP8L) — 单帧动画手工包装可恢复语义
            if (frames.size() == 1) {
                uint32_t durMs = 0;
                for (double d : durs) if (d > 0) { durMs = (uint32_t)(d * 1000.0 + 0.5); break; }
                auto anim = wrapAsAnimWebp(std::move(out), w, h, durMs);
                if (!anim.empty()) {
                    out = std::move(anim);
                    dbgPrint("[fcp] webp序列: libwebp单帧降级 → 手工包装单帧动画容器\n");
                } else {
                    out.clear();
                }
            } else {
                dbgPrint("[fcp] webp序列: libwebp降级为静态但输入%zu帧 → 回退AVIF\n",
                         frames.size());
                out.clear();
            }
        } else if (anmfCount != frames.size()) {
            // 多帧但被合并(全同帧场景) → 回退AVIF序列(逐帧保留)
            dbgPrint("[fcp] webp序列: 帧数缩水(%zu/%zu, libwebp同帧合并) → 回退AVIF\n",
                     anmfCount, frames.size());
            out.clear();
        }
    }
    return out;
}

// ============================================================================
// WebP 动画序列解码 (anim entry "data/anim.webp" 用)
// WebPAnimDecoder 逐帧 → 画布合成快照(全帧独立, 无帧间dispose依赖)
// ============================================================================
bool decodeWebpAnimSequenceLocal(const uint8_t* data, size_t size,
                                 std::vector<WebpAnimFrameLocal>& outFrames,
                                 int maxFrames) {
    outFrames.clear();
    WebPAnimDecoderOptions decOptions;
    if (!WebPAnimDecoderOptionsInit(&decOptions)) return false;
    decOptions.color_mode = MODE_RGBA;
    decOptions.use_threads = 0;
    WebPData animData = { data, size };
    WebPAnimDecoder* dec = WebPAnimDecoderNew(&animData, &decOptions);
    if (!dec) return false;

    WebPAnimInfo info;
    if (!WebPAnimDecoderGetInfo(dec, &info)) {
        WebPAnimDecoderDelete(dec);
        return false;
    }
    int got = 0;
    while (WebPAnimDecoderHasMoreFrames(dec)) {
        uint8_t* frame = nullptr;
        int ts = 0;
        if (!WebPAnimDecoderGetNext(dec, &frame, &ts)) break;
        (void)ts;
        WebpAnimFrameLocal f;
        f.w = (int)info.canvas_width;
        f.h = (int)info.canvas_height;
        f.rgba.assign(frame, frame + (size_t)f.w * f.h * 4);
        outFrames.push_back(std::move(f));
        got++;
        if (maxFrames > 0 && got >= maxFrames) break;
    }
    // 帧时长从demuxer时间轴补齐
    {
        WebPData wd = { data, size };
        WebPDemuxer* dm = WebPDemux(&wd);
        if (dm) {
            WebPIterator it;
            if (WebPDemuxGetFrame(dm, 1, &it)) {
                size_t i = 0;
                do {
                    if (i < outFrames.size())
                        outFrames[i].durationSec =
                            it.duration > 0 ? it.duration / 1000.0 : 0.1;
                    i++;
                } while (WebPDemuxNextFrame(&it));
            }
            WebPDemuxDelete(dm);
        }
    }
    WebPAnimDecoderDelete(dec);
    return !outFrames.empty();
}

// ============================================================================
// 图层编码 (WebP 优先, AVIF 回退): >64x64 有损(q95), ≤64x64 无损
// ===========================================================================
std::vector<uint8_t> encodeLayerRGBA(const uint8_t* rgba, int w, int h, float quality) {
    std::vector<uint8_t> out;
    if (!rgba || w <= 0 || h <= 0) return out;

    bool lossless = (w <= kWebpMinDim && h <= kWebpMinDim);
    // WebP 优先(出图速度); AVIF 回退(保留硬编/跨帧压缩能力)
    if (lossless) {
        out = encodeWebpLosslessRGBA(rgba, w, h);
        if (!out.empty()) return out;
        out = encodeWebpRGBA(rgba, w, h, quality);
        if (!out.empty()) return out;
        out = avifc::encodeRGBA(rgba, w, h, (int)quality, true, 8);
        if (!out.empty()) {
            dbgPrint("[fcp] 警告: %dx%d WebP无损失败, 回退AVIF无损\n", w, h);
            return out;
        }
    } else {
        out = encodeWebpRGBA(rgba, w, h, quality);
        if (!out.empty()) return out;
        out = avifc::encodeRGBA(rgba, w, h, (int)quality, false, 8);
        if (!out.empty()) {
            dbgPrint("[fcp] 警告: %dx%d WebP有损失败, 回退AVIF有损\n", w, h);
            return out;
        }
        out = avifc::encodeRGBA(rgba, w, h, (int)quality, true, 8);
        if (!out.empty()) return out;
    }
    return out; // 空=彻底失败
}

// ============================================================================
// 图层字节解码: AVIF → libavif, WebP → libwebp, PNG → stb_image
// ============================================================================
bool decodeLayerRGBA(const uint8_t* data, size_t size, int& outW, int& outH,
                     std::vector<uint8_t>& outRGBA, int* outSrcChannels) {
    outW = outH = 0;
    outRGBA.clear();
    if (outSrcChannels) *outSrcChannels = 0;
    if (!data || size < 12) return false;

    // AVIF: fyp box + avif/avis 品牌
    if (avifc::isAvifData(data, size)) {
        // AV1硬件解码加速fcp大图层加载 — decodeRGBA纯软解(libaom)
        // 1800x2400 q95静态AVIF软解秒级; 硬解可用时大图层走MF AV1 MFT
        // (静态层只取1帧, maxFrames=1避免多帧序列全解)
        // 含alpha的图层跳过硬解(MF AV1 NV12无alpha通道, 透明会变不透明)
        // avifhw::在webm插件内 — 经 avifc:: 门面
        // decodeAnimFramesLimited(maxFrames=1) 插件内自动先硬解(1帧)后软解,
        // 语义等价(硬件路径仅取1帧交付)
        if (avifc::hwDecodeAvail() == avifc::HwAvail::Yes && size > 64 * 1024 &&
            !avifc::avifHasAlphaTag(data, size)) {
            std::vector<avifc::AnimFrame> hwf;
            if (avifc::decodeAnimFramesLimited(data, size, 1, hwf, nullptr) &&
                !hwf.empty()) {
                outRGBA = std::move(hwf[0].rgba);
                outW = hwf[0].w;
                outH = hwf[0].h;
                if (outSrcChannels) *outSrcChannels = 4;
                return true;
            }
            // 硬解失败静默回退软解(常见: alpha辅轨/多item布局差异)
        }
        int w = 0, h = 0;
        std::string err;
        std::vector<uint8_t> rgba;
        if (avifc::decodeRGBA(data, size, rgba, w, h, &err)) {
            outRGBA = std::move(rgba);
            outW = w; outH = h;
            if (outSrcChannels) *outSrcChannels = 4;
            return true;
        }
        // 序列文件作为图层引用: 取第一帧
        std::vector<avifc::AnimFrame> frames;
        if (avifc::decodeAnimFrames(data, size, frames, &err) && !frames.empty()) {
            outW = frames[0].w;
            outH = frames[0].h;
            outRGBA = std::move(frames[0].rgba);
            if (outSrcChannels) *outSrcChannels = 4;
            return true;
        }
        dbgPrint("[fcp] 警告: AVIF图层解码失败: %s\n", err.c_str());
        return false;
    }

    // WebP: RIFF....WEBP
    bool isWebp = (memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0);
    if (isWebp) {
        int w = 0, h = 0;
        uint8_t* px = WebPDecodeRGBA(data, size, &w, &h);
        if (!px || w <= 0 || h <= 0) { if (px) WebPFree(px); return false; }
        outRGBA.assign(px, px + (size_t)w * h * 4);
        WebPFree(px);
        outW = w; outH = h;
        if (outSrcChannels) *outSrcChannels = 4;
        return true;
    }

    // PNG (或其他 stb 支持格式)
    int w = 0, h = 0, ch = 0;
    unsigned char* px = stbi_load_from_memory(data, (int)size, &w, &h, &ch, 4);
    if (!px || w <= 0 || h <= 0) { if (px) stbi_image_free(px); return false; }
    outRGBA.assign(px, px + (size_t)w * h * 4);
    stbi_image_free(px);
    // 原始通道数（灰度检测用）
    int infoW, infoH, infoComp;
    if (stbi_info_from_memory(data, (int)size, &infoW, &infoH, &infoComp) && outSrcChannels)
        *outSrcChannels = infoComp;
    outW = w; outH = h;
    return true;
}

// ============================================================================
// stack.xml 属性提取（与 editor.cpp ora 解析相同的最小解析器）
// 边界限定: key 前必须是 '<' 或空白, 防止 "y=\"" 误匹配 "opacity=\"...\"" 尾部
// ============================================================================
static std::string extractAttr(const std::string& tag, const char* key) {
    std::string pat = std::string(key) + "=\"";
    size_t pos = 0;
    while ((pos = tag.find(pat, pos)) != std::string::npos) {
        if (pos == 0 || tag[pos-1] == ' ' || tag[pos-1] == '\t' ||
            tag[pos-1] == '\n' || tag[pos-1] == '<')
            break;
        pos += 1; // 前一字符不是边界(如opacity的'y="'), 继续找
    }
    if (pos == std::string::npos) return "";
    auto end = tag.find('"', pos + pat.size());
    if (end == std::string::npos) return "";
    return tag.substr(pos + pat.size(), end - pos - pat.size());
}

static bool hasAttr(const std::string& tag, const char* key) {
    return !extractAttr(tag, key).empty() || tag.find(std::string(" ") + key + "=\"") != std::string::npos;
}

// ============================================================================
// (#3045④) 渐进解码中断令牌 — 全局解析代数: 视图切换时 bump,
// 携带旧代数的在途 parseFcp 逐层检查落代后中止(避免大档解码空转占核)
// ============================================================================
static std::atomic<uint64_t> s_fcpParseGen{1};
uint64_t fcpParseGenBump() {
    return s_fcpParseGen.fetch_add(1, std::memory_order_relaxed) + 1;
}
uint64_t fcpParseGenCurrent() {
    return s_fcpParseGen.load(std::memory_order_relaxed);
}

// ============================================================================
// FCP/ORA 加载（公共实现）
// strictFcp=true  : 仅接受 mimetype=image/x-fcp（parseFcp）
// strictFcp=false : 接受 image/x-fcp 或 image/openraster（parseOraOrFcp, 转码用）
// gen: (#3045④) >0 时逐层检查代数, 落后即中止(0=不检查, 默认)
// ============================================================================
static bool parseLayeredImpl(const uint8_t* data, size_t size, FcpDocument& outDoc,
                             bool strictFcp, bool onlyFirstAnimFrame = false,
                             bool keepImageNative = false, int pageFilter = -1,
                             const std::string& keyPath = std::string(),   // (#3038)
                             uint64_t gen = 0) {
    outDoc = FcpDocument{};
    if (!data || size < 22) return false;

    auto entries = zipReadEntries(data, size);
    if (entries.empty()) return false;

    // 校验 mimetype（FCP身份 / ORA兼容身份）
    int mtIdx = zipFindFile(entries, "mimetype");
    if (mtIdx >= 0) {
        auto mt = zipExtractFile(data, size, entries[mtIdx]);
        std::string mtStr(mt.begin(), mt.end());
        if (strictFcp) {
            if (mtStr != kMimetype) return false;
        } else {
            if (mtStr != kMimetype && mtStr != "image/openraster") return false;
        }
    } else {
        return false;
    }

    // stack.xml
    int sIdx = zipFindFile(entries, "stack.xml");
    if (sIdx < 0) return false;
    // (#3038) 全加密档: stack.xml为FCE负载, 会话无主密钥→整体解析失败
    // (调用方据此判定需密码; 看图gate先弹密码后再解码)
    std::vector<uint8_t> xmlBytes;
    if (!extractPlainEntry(data, size, entries, sIdx, keyPath, xmlBytes)) return false;
    std::string stackXml(xmlBytes.begin(), xmlBytes.end());

    // 画布尺寸（边界限定: 防止 y=" 误匹配 opacity="..." 尾部）
    {
        auto pos = stackXml.find("w=\"");
        if (pos != std::string::npos) outDoc.canvasW = std::atoi(stackXml.c_str() + pos + 3);
        pos = stackXml.find("h=\"");
        if (pos != std::string::npos) outDoc.canvasH = std::atoi(stackXml.c_str() + pos + 3);
    }
    if (outDoc.canvasW <= 0 || outDoc.canvasH <= 0) return false;

    // 动画全局设置 (<image fcc_anim="1" fcc_fps="12.0" fcc_interp="0">)
    {
        // 定位 <image 开始标签 (跳过 <?xml ...?> 声明)
        auto imgPos = stackXml.find("<image");
        auto imgTagEnd = (imgPos != std::string::npos) ? stackXml.find('>', imgPos) : std::string::npos;
        std::string imgTag = (imgPos != std::string::npos && imgTagEnd != std::string::npos)
            ? stackXml.substr(imgPos, imgTagEnd - imgPos + 1) : std::string();
        if (!imgTag.empty()) {
            // P7: 根元素 fcc_version（缺失=1；损坏容错=1）
            outDoc.formatVersion = compat::stackXmlFccVersion(stackXml);
            if (compat::fcpReadOnly(outDoc.formatVersion))
                dbgPrint("[fcp] 警告: 文件格式版本较新 fcc_version=%d (本版支持 %d), "
                         "以只读方式打开\n", outDoc.formatVersion, compat::kFcpFormatVersion);
            if (hasAttr(imgTag, "fcc_anim") && extractAttr(imgTag, "fcc_anim") == "1")
                outDoc.anim.enabled = true;
            auto fps = extractAttr(imgTag, "fcc_fps");
            if (!fps.empty()) outDoc.anim.fps = std::atof(fps.c_str());
            if (outDoc.anim.fps <= 0) outDoc.anim.fps = 12.0;
            auto interp = extractAttr(imgTag, "fcc_interp");
            if (!interp.empty()) outDoc.anim.interpolation = std::atoi(interp.c_str());
            // (#2957) 画布旋转/翻转标记(缺失=默认0/无翻转, 旧档零兼容)
            outDoc.canvas.rot = std::atoi(extractAttr(imgTag, "fcc_canvas_rot").c_str());
            outDoc.canvas.rot = ((outDoc.canvas.rot % 360) + 360) % 360;
            outDoc.canvas.flipH = hasAttr(imgTag, "fcc_canvas_flip_h");
            outDoc.canvas.flipV = hasAttr(imgTag, "fcc_canvas_flip_v");
        }
    }

    // 第一遍: 收集图层标签 + 探测图像尺寸（不解码像素）
    // 用于Krita兼容检测: 存在图层尺寸≠画布尺寸 → stack.xml是top-down顺序
    // (Krita等第三方工具规范与OpenRaster相反), 需反转图层顺序
    struct RawLayer {
        std::string tag;
        std::string src;
        int lw = 0, lh = 0;
    };
    std::vector<RawLayer> rawLayers;
    bool hasCroppedLayer = false;
    {
        size_t searchPos = 0;
        while (true) {
            auto layerPos = stackXml.find("<layer", searchPos);
            if (layerPos == std::string::npos) break;
            auto layerEnd = stackXml.find("/>", layerPos);
            if (layerEnd == std::string::npos) break;
            std::string tag = stackXml.substr(layerPos, layerEnd - layerPos + 2);
            searchPos = layerEnd + 2;

            RawLayer rl;
            rl.tag = std::move(tag);
            rl.src = extractAttr(rl.tag, "src");
            if (rl.src.empty()) continue;
            // (#3002风主令) 逐页解码: 归属其他页(fcc_page≠pageFilter)的层直接跳过 —
            // 连尺寸探测要的整层字节解压也不做(公共层 page<0 恒保留)。多页文档
            // 看图/预览条按页出图的成本 = 该页图层数, 不再是全档图层数。
            if (pageFilter >= 0) {
                auto pgAttr = extractAttr(rl.tag, "fcc_page");
                int lp = pgAttr.empty() ? -1 : std::atoi(pgAttr.c_str());
                if (lp >= 0 && lp != pageFilter) continue;
            }
            int fi = zipFindFile(entries, rl.src);
            if (fi < 0) continue;
            auto imgBytes = zipExtractFile(data, size, entries[fi]);
            if (imgBytes.empty()) continue;
            // 探测尺寸（不解码像素）: AVIF→avifc::probeSize, WebP→WebPGetInfo, PNG→stbi_info
            int pw = 0, ph = 0;
            if (fcp::crypto::isEncryptedPayload(imgBytes.data(), imgBytes.size())) {
                // (#3038) FCE加密负载: 不可探测尺寸(留0), Krita反转判定仅ORA生效
            } else if (avifc::isAvifData(imgBytes.data(), imgBytes.size())) {
                avifc::probeSize(imgBytes.data(), imgBytes.size(), pw, ph);
            } else if (imgBytes.size() >= 12 && memcmp(imgBytes.data(), "RIFF", 4) == 0 &&
                memcmp(imgBytes.data() + 8, "WEBP", 4) == 0) {
                if (!WebPGetInfo(imgBytes.data(), imgBytes.size(), &pw, &ph)) {
                    pw = ph = 0;
                }
            } else {
                int iw = 0, ih = 0, ic = 0;
                if (stbi_info_from_memory(imgBytes.data(), (int)imgBytes.size(), &iw, &ih, &ic)) {
                    pw = iw; ph = ih;
                }
            }
            rl.lw = pw; rl.lh = ph;
            if (rl.lw > 0 && rl.lh > 0 &&
                (rl.lw != outDoc.canvasW || rl.lh != outDoc.canvasH))
                hasCroppedLayer = true;
            rawLayers.push_back(std::move(rl));
        }
    }

    // Krita兼容: top-down顺序反转 (与 editor.cpp/image_decoder.cpp ora加载一致)
    // 注意: 仅对 ORA 容器做反转检测 — FCP 的图层顺序(bottom-up)是fcc自身的
    // 规范,cropped图层是合法状态(fcc保存不强制画布化图层), 反转会破坏顺序!
    bool isFcpContainer = (mtIdx >= 0); // ftyp已校验: strictFcp→fcp; ora→openraster
    {
        auto mtb = zipExtractFile(data, size, entries[mtIdx]);
        std::string mts(mtb.begin(), mtb.end());
        isFcpContainer = (mts == kMimetype);
    }
    if (hasCroppedLayer && !isFcpContainer)
        std::reverse(rawLayers.begin(), rawLayers.end());

    // 第二遍: 解码图层像素
    int firstAnimIdx = -1; // (#2974) onlyFirstAnimFrame首帧组号(-1=未见动画层)
    for (auto& rl : rawLayers) {
        // (#3045④) 中断检查: 落后代数=视图已切换, 中止本次解析(半档不可用,
        // 调用方按需重启; 逐层粒度足够 — 单层AVIF/WebP解码即为慢路径主体)
        if (gen != 0 && gen < fcpParseGenCurrent()) {
            dbgPrint("[fcp] (#3045) 解析中止: gen=%llu 落后于当前代数(视图切换)\n",
                     (unsigned long long)gen);
            return false;
        }
        const std::string& tag = rl.tag;
        FcpLayerInfo info;
        info.src = rl.src;
        info.name = extractAttr(tag, "name");
        info.fccType = extractAttr(tag, "fcc_type");
        info.curves = extractAttr(tag, "fcc_curves");
        info.textboxes = extractAttr(tag, "fcc_textboxes");   // (#2947) 文本层可编辑项串
        // (#2820/#13997) 矢量图模式属性
        info.vstyles = extractAttr(tag, "fcc_vstyle");
        info.vectorMode = extractAttr(tag, "fcc_vector") == "1";
        info.adjustStr = extractAttr(tag, "fcc_adjust");
        // (#2749) 图层身份(histId)/调色范围链接/线框蒙版反相
        {
            auto idAttr = extractAttr(tag, "fcc_layer_id");
            if (!idAttr.empty())
                info.layerId = (uint32_t)std::strtoul(idAttr.c_str(), nullptr, 10);
            // (#3052) 图层继承目标(fcc_inherit=上游层histId; 0/缺失=不继承)
            {
                auto inhAttr = extractAttr(tag, "fcc_inherit");
                if (!inhAttr.empty())
                    info.inheritId = (uint32_t)std::strtoul(inhAttr.c_str(), nullptr, 10);
            }
            info.adjustMaskStr = extractAttr(tag, "fcc_adjust_mask");
            size_t pos = 0;
            while (pos < info.adjustMaskStr.size()) {
                size_t comma = info.adjustMaskStr.find(',', pos);
                std::string v = info.adjustMaskStr.substr(
                    pos, comma == std::string::npos ? std::string::npos : comma - pos);
                uint32_t id = (uint32_t)std::strtoul(v.c_str(), nullptr, 10);
                if (id) info.maskLinks.push_back(id);
                if (comma == std::string::npos) break;
                pos = comma + 1;
            }
            info.inverted = extractAttr(tag, "fcc_mask_invert") == "1";
        }
        {
            auto op = extractAttr(tag, "opacity");
            if (!op.empty()) info.opacity = (float)std::atof(op.c_str());
        }
        if (tag.find("visibility=\"hidden\"") != std::string::npos) info.visible = false;
        if (hasAttr(tag, "fcc_locked") && extractAttr(tag, "fcc_locked") == "1") info.locked = true;
        // (#3038) 图层加密槽(fcc_enc; 缺失=0未加密)
        {
            auto enc = extractAttr(tag, "fcc_enc");
            if (!enc.empty()) info.encSlot = std::atoi(enc.c_str());
        }
        // (#2944) 页面归宿 fcc_page(0-based; 缺失=-1 未标注)
        {
            auto pg = extractAttr(tag, "fcc_page");
            if (!pg.empty()) info.page = std::atoi(pg.c_str());
        }
        {
            auto x = extractAttr(tag, "x");
            auto y = extractAttr(tag, "y");
            if (!x.empty()) info.offX = std::atoi(x.c_str());
            if (!y.empty()) info.offY = std::atoi(y.c_str());
            // (#3046) 图层 offset 偏移(fcc_offX/fcc_offY; 双缺失=默认0/0,
            // 兼容codec唯一口径 — 边界安全+%.9g无损往返)
            compat::parseFccOffAttrs(tag, info.fccOffX, info.fccOffY);
        }
        // (#2944图像层) 摆放缩放/旋转 + 自有标记(透传, 编辑器桥接用)
        {
            info.image = extractAttr(tag, "fcc_img") == "1";
            info.imgEdited = extractAttr(tag, "fcc_img_edit") == "1";
            info.imgHash = extractAttr(tag, "fcc_img_h");
            info.imgBbox = extractAttr(tag, "fcc_img_bbox");
            info.imgMat = extractAttr(tag, "fcc_img_m");
            info.objIdx = extractAttr(tag, "fcc_objidx");   // (#2952 D3/R4) 对象层锚点透传
            info.objSegs = extractAttr(tag, "fcc_objsegs"); // (#2968) 合并curve层分段表透传
            auto sx = extractAttr(tag, "fcc_scale_x");
            auto sy = extractAttr(tag, "fcc_scale_y");
            auto rot = extractAttr(tag, "fcc_rotation");
            if (!sx.empty()) info.scaleX = (float)std::atof(sx.c_str());
            if (!sy.empty()) info.scaleY = (float)std::atof(sy.c_str());
            if (!rot.empty()) info.rotation = (float)std::atof(rot.c_str());
        }
        // 动画帧图层属性
        if (hasAttr(tag, "fcc_anim_frame") && extractAttr(tag, "fcc_anim_frame") == "1") {
            info.isAnimationFrame = true;
            auto idx = extractAttr(tag, "fcc_anim_idx");
            if (!idx.empty()) info.animFrameIdx = std::atoi(idx.c_str());
            else info.animFrameIdx = 0;   // legacy容错(缺idx=首帧)
            auto durMs = extractAttr(tag, "fcc_frame_dur");
            if (!durMs.empty()) info.frameDurationSec = std::atoi(durMs.c_str()) / 1000.0;
            if (info.frameDurationSec <= 0) info.frameDurationSec = 0.1;
            auto interp = extractAttr(tag, "fcc_frame_interp");
            if (!interp.empty()) info.frameInterp = std::atoi(interp.c_str());
            // (#3067 F5) SMIL参数集: 样条keySplines/循环次数/叠加(旧文件缺省默认值)
            {
                auto sp = extractAttr(tag, "fcc_frame_spline");
                if (!sp.empty()) {
                    std::vector<float> ns;   // "x1 y1 x2 y2"(空格/逗号容错)
                    if (svganim::parseNums(sp, ns) && ns.size() == 4)
                        for (int i = 0; i < 4; ++i) info.frameSpline[i] = ns[i];
                }
                auto rep = extractAttr(tag, "fcc_frame_repeat");
                if (!rep.empty()) info.frameRepeat = std::atoi(rep.c_str());
                if (info.frameRepeat == 0) info.frameRepeat = -1;   // 0非法→无限
                auto add = extractAttr(tag, "fcc_frame_additive");
                if (!add.empty()) info.frameAdditive = std::atoi(add.c_str()) ? 1 : 0;
            }
        } else {
            // (#15159-3风主令) 动画标记关闭层: 帧归宿还原(编辑器分组保留;
            // 播放/合成本层不参与)。缺省-1=公共背景层(legacy无属性)。
            auto idx = extractAttr(tag, "fcc_anim_idx");
            info.animFrameIdx = idx.empty() ? -1 : std::atoi(idx.c_str());
        }
        info.canvasW = outDoc.canvasW;
        info.canvasH = outDoc.canvasH;

        // 序列条目 = data/anim.webp(默认) 或 data/anim.avif(回退)
        bool isSeqEntry = info.isAnimationFrame &&
                          (info.src == kAnimSeqEntry || info.src == kAnimSeqEntryAvif);
        if (isSeqEntry) {
            // 惰性解码动画序列缓存(同一ZIP内多帧共享一次解码)
            // 序列解码缓存: 同一条目数据只软解一次(编辑/看图切换秒开)
            static thread_local std::vector<avifc::AnimFrame> tl_animFrames;
            static thread_local std::string tl_animSrc;
            static thread_local const uint8_t* tl_zipData = nullptr;
            if (tl_animSrc != info.src || tl_zipData != data) {
                int ai = zipFindFile(entries, info.src);
                if (ai < 0) { tl_animSrc.clear(); continue; }
                // (#3038) 序列条目FCE加密(整帧组共享条目随首层加密): 解密失败=
                // 引用该条目的全部帧层锁定
                std::vector<uint8_t> ab;
                if (!extractPlainEntry(data, size, entries, ai, keyPath, ab)) {
                    info.encLocked = true;
                    tl_animSrc.clear();
                    outDoc.layers.push_back(std::move(info));
                    continue;
                }
                if (ab.empty()) continue;
                if (avifc::seqDecodeCached(ab.data(), ab.size(), tl_animFrames)) {
                    tl_animSrc = info.src;
                    tl_zipData = data;
                } else if (info.src == kAnimSeqEntry) {
                    // anim.webp 序列(WebPAnimDecoder; avif缓存不适用)
                    std::vector<WebpAnimFrameLocal> wf;
                    int maxFrames = onlyFirstAnimFrame ? 1 : 0;
                    if (decodeWebpAnimSequenceLocal(ab.data(), ab.size(), wf, maxFrames)) {
                        tl_animFrames.resize(wf.size());
                        for (size_t wi = 0; wi < wf.size(); wi++) {
                            tl_animFrames[wi].rgba = std::move(wf[wi].rgba);
                            tl_animFrames[wi].w = wf[wi].w;
                            tl_animFrames[wi].h = wf[wi].h;
                            tl_animFrames[wi].durationSec = wf[wi].durationSec;
                        }
                        tl_animSrc = info.src;
                        tl_zipData = data;
                    } else {
                        dbgPrint("[fcp] 警告: 动画序列(webp)解码失败: %s\n",
                                 info.src.c_str());
                        tl_animSrc.clear();
                        continue;
                    }
                } else {
                    std::string aerr;
                    // onlyFirstAnimFrame: 只解首帧(静态合成/缩略图秒开);
                    // ⚠️不写序列缓存(只有1帧会污染缓存导致后续越界) —
                    // 全帧由播放器渐进解码路径写入
                    int maxFrames = onlyFirstAnimFrame ? 1 : 0;
                    if (avifc::decodeAnimFramesLimited(ab.data(), ab.size(), maxFrames,
                                                       tl_animFrames, &aerr)) {
                        if (maxFrames <= 0)
                            avifc::seqCachePut(ab.data(), ab.size(), tl_animFrames);
                        tl_animSrc = info.src;
                        tl_zipData = data;
                    } else {
                        dbgPrint("[fcp] 警告: 动画序列解码失败: %s (%s)\n",
                                 info.src.c_str(), aerr.c_str());
                        tl_animSrc.clear();
                        continue;
                    }
                }
            }
            if (info.animFrameIdx < 0 ||
                info.animFrameIdx >= (int)tl_animFrames.size()) {
                // (#3075 问题1) 矢量帧层保留: 越界(onlyFirstAnimFrame 时序列只解
                // 1 帧)不丢弃——曲线数据与像素解帧无关, 后续
                // attachVectorFrameAnimTracks 需要全部帧层矢量数据构建看图
                // 矢量求值轨道; 无像素(画布占位), 看图渲染由 overlay 矢量链承担
                bool vecFrameL = (info.fccType == "curve" || info.fccType == "curve-text") &&
                                 info.vectorMode && !info.curves.empty();
                if (vecFrameL) {
                    info.w = outDoc.canvasW;
                    info.h = outDoc.canvasH;
                    outDoc.layers.push_back(std::move(info));
                    continue;
                }
                // onlyFirstAnimFrame模式: 首帧之外的图层跳过是预期行为(不刷日志)
                if (!onlyFirstAnimFrame)
                    dbgPrint("[fcp] 警告: 动画帧索引越界 %d/%zu\n",
                             info.animFrameIdx, tl_animFrames.size());
                continue;
            }
            auto& af = tl_animFrames[info.animFrameIdx];
            // 帧时长未显式指定时用序列内时长
            if (!hasAttr(tag, "fcc_frame_dur")) info.frameDurationSec = af.durationSec;
            info.w = af.w;
            info.h = af.h;
            info.rgba = af.rgba; // copy (多图层引用同帧)
            info.isGraySource = false;
            outDoc.layers.push_back(std::move(info));
            continue;
        }

        // onlyFirstAnimFrame(阶段1秒开路径)时独立文件动画帧只解首帧组,
        // 其余帧组跳过(层信息不完整但阶段1只需首帧合成显示; 阶段2全解)
        // — 修复28层1800x2400独立AVIF全量软解4.3s卡UI
        // (#2974) 首帧组=首个出现的动画帧组(帧号), 组内多层全部保留(帧画面=层集)
        if (onlyFirstAnimFrame && info.isAnimationFrame) {
            if (firstAnimIdx < 0) firstAnimIdx = info.animFrameIdx;
            if (info.animFrameIdx != firstAnimIdx) continue;
        }

        int fi = zipFindFile(entries, info.src);
        if (fi < 0) continue;
        // (#3038) 图层条目解密: FCE且槽未解锁→锁定层(无像素入档, 编辑器🔒显示,
        // rawEntry=密文字节供保存透传不丢数据); 认证失败同样锁定(保守不显示)
        auto imgRaw = zipExtractFile(data, size, entries[fi]);
        std::vector<uint8_t> imgPlain;
        if (!fcp::crypto::plainEntryBytes(keyPath, imgRaw.data(), imgRaw.size(), imgPlain)) {
            info.encLocked = true;
            info.rawEntry = std::move(imgRaw);   // 密文透传保数据(#2955机制复用)
            outDoc.layers.push_back(std::move(info));
            continue;
        }
        if (imgPlain.empty()) continue;

        int lw = 0, lh = 0, srcCh = 0;
        std::vector<uint8_t> rgba;
        if (!decodeLayerRGBA(imgPlain.data(), imgPlain.size(), lw, lh, rgba, &srcCh)) continue;
        info.w = lw; info.h = lh;
        info.isGraySource = (srcCh > 0 && srcCh <= 2);

        bool isMaskL = (info.fccType == "mask");
        bool isCurveL = (info.fccType == "curve" || info.fccType == "curve-text");
        if (isMaskL) {
            // (#2750) 蒙版层=完整RGBA像素: rgba原样保留(直通alpha=强度);
            // 旧版灰度mask文件: 灰度值=强度 → 展开RGB=0/A=R
            if (info.isGraySource) {
                for (size_t i = 0; i < (size_t)lw * lh; i++) {
                    uint8_t g = rgba[i * 4];
                    rgba[i * 4 + 0] = 0; rgba[i * 4 + 1] = 0;
                    rgba[i * 4 + 2] = 0; rgba[i * 4 + 3] = g;
                }
            }
            info.rgba = std::move(rgba);
        } else if (isCurveL) {
            // 线框层: eraseMask = RGBA→alpha(灰度mask文件取R通道)
            info.eraseMask.assign((size_t)lw * lh, 0);
            int chan = info.isGraySource ? 0 : 3;
            for (size_t i = 0; i < (size_t)lw * lh; i++)
                info.eraseMask[i] = rgba[i * 4 + chan];
            // (#2830) 矢量图线框层: 保存时烘焙的渲染像素随层保留 —
            // compositeFcp 的 vecPix 条件需 rgba 非空(与保存侧转写
            // isCurveData&&vectorMode&&rgba 对称), 看图/缩略图CPU合成
            // 才含矢量渲染效果; 非矢量线框层仅限编辑范围不产出像素不保留
            if (info.vectorMode)
                info.rgba = std::move(rgba);
        } else {
            info.rgba = std::move(rgba);
        }

        // Krita兼容画布化: 图层尺寸≠画布 → 像素铺到全画布缓冲(透明填充),
        // offX/offY归零 (与 editor.cpp 加载Krita ORA 的处理一致)
        // 目的: 重新编码后所有图层尺寸==画布 → 读取方不会误判为Krita
        // top-down顺序而错误反转图层顺序 (bottom-up规范)
        // (#2960) keepImageNative: PDF图像对象层(fcc_img)保持原生尺寸+偏移不画布化 —
        // 编辑器合并增量页片段须与全量载入同口径(摆放经 offX/offY/scale/rotation)。
        if ((lw != outDoc.canvasW || lh != outDoc.canvasH) &&
            !(keepImageNative && info.image)) {
            int cw = outDoc.canvasW, ch = outDoc.canvasH;
            if (isCurveL) {
                std::vector<uint8_t> full((size_t)cw * ch, 0);
                int dX0 = std::max(0, info.offX), dY0 = std::max(0, info.offY);
                int dX1 = std::min(cw, info.offX + lw), dY1 = std::min(ch, info.offY + lh);
                int sX0 = std::max(0, -info.offX), sY0 = std::max(0, -info.offY);
                for (int y = dY0; y < dY1; y++) {
                    const uint8_t* s = info.eraseMask.data() + (size_t)(sY0 + y - dY0) * lw + sX0;
                    uint8_t* d = full.data() + (size_t)y * cw + dX0;
                    memcpy(d, s, (size_t)(dX1 - dX0));
                }
                info.eraseMask = std::move(full);
                // (#2830) 矢量层保留的渲染像素同步画布化(与w/h/off改写一致,
                // 否则vecPix尺寸条件失败)
                if (info.vectorMode && info.rgba.size() == (size_t)lw * lh * 4) {
                    std::vector<uint8_t> fullRgba((size_t)cw * ch * 4, 0);
                    for (int y = dY0; y < dY1; y++) {
                        const uint8_t* s = info.rgba.data() + ((size_t)(sY0 + y - dY0) * lw + sX0) * 4;
                        uint8_t* d = fullRgba.data() + ((size_t)y * cw + dX0) * 4;
                        memcpy(d, s, (size_t)(dX1 - dX0) * 4);
                    }
                    info.rgba = std::move(fullRgba);
                }
            } else {
                std::vector<uint8_t> full((size_t)cw * ch * 4, 0);
                int dX0 = std::max(0, info.offX), dY0 = std::max(0, info.offY);
                int dX1 = std::min(cw, info.offX + lw), dY1 = std::min(ch, info.offY + lh);
                int sX0 = std::max(0, -info.offX), sY0 = std::max(0, -info.offY);
                for (int y = dY0; y < dY1; y++) {
                    const uint8_t* s = info.rgba.data() + ((size_t)(sY0 + y - dY0) * lw + sX0) * 4;
                    uint8_t* d = full.data() + ((size_t)y * cw + dX0) * 4;
                    memcpy(d, s, (size_t)(dX1 - dX0) * 4);
                }
                info.rgba = std::move(full);
            }
            info.w = cw; info.h = ch;
            info.offX = 0; info.offY = 0;
        }
        outDoc.layers.push_back(std::move(info));
    }

    // (#3045④) 元数据条目前中断检查(用户元数据可含大音频条目)
    if (gen != 0 && gen < fcpParseGenCurrent()) return false;

    // 容器元数据条目(可选): ".fcc.json"(#15375 不兼容老数据, 无旧档回退)
    {
        int mIdx = zipFindFile(entries, kFcpMetaEntry);
        if (mIdx >= 0) {
            // (#3038) FCE加密条目解密(无密钥=元数据不可见, 其余解析结果保留)
            std::vector<uint8_t> mb;
            if (extractPlainEntry(data, size, entries, mIdx, keyPath, mb))
                outDoc.metadataJson.assign(mb.begin(), mb.end());
        }
    }

    // (#3036) 撤销/重做历史条目(可选): ".fcc.history.json"
    {
        int hIdx = zipFindFile(entries, kFcpHistoryEntry);
        if (hIdx >= 0) {
            std::vector<uint8_t> hb;   // (#3038) 同解密口径
            if (extractPlainEntry(data, size, entries, hIdx, keyPath, hb))
                outDoc.historyJson.assign(hb.begin(), hb.end());
        }
    }

    // 用户元数据条目(可选, 零像素解码): metadata/manifest.json + metadata/data/N
    // 支持不限个数不限长度的文本/二进制/音频条目; 旧fcp无manifest时保持空(向后兼容)
    parseMetadataItemsFromZip(data, size, entries, outDoc.metadataItems, keyPath);
    // 帧级条目(frame>=0)分发到对应动画帧图层(播放时audio播/text歌词)
    // 分发按stack.xml的fcc_anim_idx建帧序→图层映射 — 与像素是否解码无关
    // (onlyFirstAnimFrame模式下非首帧层被跳过,但其元数据仍要可到达:
    //  匹配不到已解码层时暂存outDoc.frameMetaByIdx, 播放器时间轴直接取用)
    if (!outDoc.metadataItems.empty()) {
        // stack.xml帧序→(图层在outDoc.layers中的下标); 逐<layer>扫描(纯文本)
        // bottom-up文档序与fcc_anim_idx(打包时=出现序)一致
        std::vector<int> idxToLayer;  // idxToLayer[animIdx]=layers下标(-1=该帧层未被解码)
        {
            int animSeen = 0;
            for (const auto& rl : rawLayers) {
                if (!rl.tag.empty() &&
                    rl.tag.find("fcc_anim_frame=\"1\"") != std::string::npos) {
                    auto idxStr = extractAttr(rl.tag, "fcc_anim_idx");
                    int ai = idxStr.empty() ? animSeen : std::atoi(idxStr.c_str());
                    while ((int)idxToLayer.size() <= ai) idxToLayer.push_back(-1);
                    idxToLayer[ai] = -2; // 占位: 待第二遍解码后回填实际下标
                    animSeen++;
                }
            }
        }
        // 回填: 遍历已解码图层按animFrameIdx对应(解码层保留原始idx)
        {
            std::vector<int> filled(idxToLayer.size(), -1);
            for (size_t li = 0; li < outDoc.layers.size(); li++) {
                const auto& l = outDoc.layers[li];
                if (!l.isAnimationFrame) continue;
                int ai = l.animFrameIdx;
                if (ai >= 0 && ai < (int)filled.size()) filled[ai] = (int)li;
            }
            for (size_t k = 0; k < idxToLayer.size(); k++)
                if (idxToLayer[k] == -2) idxToLayer[k] = filled[k];
        }
        std::vector<FcpMetadataItem> fileLevel;
        fileLevel.reserve(outDoc.metadataItems.size());
        for (auto& it : outDoc.metadataItems) {
            if (it.frame < 0) { fileLevel.push_back(std::move(it)); continue; }
            // A3(#2859): frame_layer(帧图层histId稳定身份)优先 — 插帧/重排后
            // 仍精准归属; 未声明(旧档)走frame序号映射
            int li = -1;
            if (it.frameLayer > 0) {
                for (size_t k = 0; k < outDoc.layers.size(); k++) {
                    if (outDoc.layers[k].isAnimationFrame &&
                        outDoc.layers[k].layerId == (uint32_t)it.frameLayer) {
                        li = (int)k;
                        break;
                    }
                }
            }
            if (li < 0 && it.frame < (int)idxToLayer.size())
                li = idxToLayer[it.frame];
            if (li >= 0) {
                outDoc.layers[li].frameMetadata.push_back(std::move(it));
            } else {
                // 该帧层未被解码(onlyFirst模式): 存回fileLevel保留frame标记,
                // 播放器(loadImpl)用firstDoc全层元数据路径读取
                fileLevel.push_back(std::move(it));
            }
        }
        outDoc.metadataItems = std::move(fileLevel);   // metadataItems留文件级+未匹配帧级
    }


    outDoc.loaded = !outDoc.layers.empty();
    if (!outDoc.loaded) {
        // 无图层条目时尝试 mergedimage.png 作为单层（第三方ORA容错）
        int miIdx = zipFindFile(entries, "mergedimage.png");
        if (miIdx >= 0) {
            auto mb = zipExtractFile(data, size, entries[miIdx]);
            int lw = 0, lh = 0, srcCh = 0;
            std::vector<uint8_t> rgba;
            if (decodeLayerRGBA(mb.data(), mb.size(), lw, lh, rgba, &srcCh) &&
                lw > 0 && lh > 0) {
                FcpLayerInfo info;
                info.name = "mergedimage";
                info.fccType = "normal";
                info.w = lw; info.h = lh;
                info.rgba = std::move(rgba);
                info.canvasW = lw; info.canvasH = lh;
                info.isGraySource = (srcCh > 0 && srcCh <= 2);
                outDoc.layers.push_back(std::move(info));
                if (outDoc.canvasW == lw && outDoc.canvasH == lh) outDoc.loaded = true;
                // mergedimage尺寸=画布时才有效; 否则仍视为失败
            }
        }
    }
    return outDoc.loaded;
}

bool parseFcp(const uint8_t* data, size_t size, FcpDocument& outDoc,
              bool onlyFirstAnimFrame, bool keepImageNative, int pageFilter,
              const std::string& keyPath, uint64_t gen) {
    return parseLayeredImpl(data, size, outDoc, true, onlyFirstAnimFrame,
                            keepImageNative, pageFilter, keyPath, gen);
}

bool parseOraOrFcp(const uint8_t* data, size_t size, FcpDocument& outDoc,
                   const std::string& keyPath) {
    return parseLayeredImpl(data, size, outDoc, false, false, false, -1, keyPath);
}

// 公共: 读文件字节 (Windows宽字符路径 + UTF-8路径)
static bool readFileBytesImpl(const std::string& path, std::vector<uint8_t>& bytes) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return false;
    std::wstring wpath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    FILE* f = _wfopen(wpath.c_str(), L"rb");
#else
    FILE* f = fopen(path.c_str(), "rb");
#endif
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return false; }
    bytes.resize((size_t)sz);
    size_t rd = fread(bytes.data(), 1, bytes.size(), f);
    fclose(f);
    return rd == bytes.size();
}

bool loadFcp(const std::string& path, FcpDocument& outDoc,
             bool onlyFirstAnimFrame, bool keepImageNative, int pageFilter) {
    // (#3045④) mmap零拷贝优先: 大档条目按需换页(部分条目I/O, pageFilter跳页
    // 不触盘), 回退 readFileBytes 全量读入
    MappedFile mapped;
    std::vector<uint8_t> bytes;
    const uint8_t* data = nullptr;
    size_t size = 0;
    if (mapped.open(path) && mapped.ok() && mapped.size() > 0) {
        data = mapped.data();
        size = mapped.size();
    } else {
        if (!readFileBytesImpl(path, bytes)) return false;
        data = bytes.data();
        size = bytes.size();
    }
    // (#3038) path即加密会话索引(已解锁槽→解密成功)
    return parseFcp(data, size, outDoc, onlyFirstAnimFrame,
                    keepImageNative, pageFilter, path);
}

bool loadOraOrFcp(const std::string& path, FcpDocument& outDoc) {
    std::vector<uint8_t> bytes;
    if (!readFileBytesImpl(path, bytes)) return false;
    return parseOraOrFcp(bytes.data(), bytes.size(), outDoc, path);   // (#3038)
}

// fcc_adjust "k=v,k=v" → 参数数值 (键表与editor::encodeAdjustAttr一致)
FcpAdjustVals parseAdjustStr(const std::string& s) {
    FcpAdjustVals v;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t eq = s.find('=', pos);
        if (eq == std::string::npos) break;
        std::string k = s.substr(pos, eq - pos);
        size_t comma = s.find(',', eq);
        float f = (float)std::atof(s.substr(eq + 1,
            (comma == std::string::npos ? s.size() : comma) - eq - 1).c_str());
        if      (k == "he") v.he = f;
        else if (k == "hh") v.hh = f;
        else if (k == "hs") v.hs = f;
        else if (k == "bb") v.bb = f;
        else if (k == "bc") v.bc = f;
        else if (k == "sh") v.sh = f;
        else if (k == "ss") v.ss = f;
        else if (k == "sl") v.sl = f;
        else if (k == "lb") v.lb = f;
        else if (k == "lw") v.lw = f;
        else if (k == "lg") v.lg = f;
        else if (k == "ct") v.ct = f;
        else if (k == "ci") v.ci = f;
        else if (k == "br") v.br = f;
        else if (k == "sa") v.sa = f;
        else if (k == "na") v.na = f;
        else if (k == "va") v.va = f;
        else if (k == "vs") v.vs = f;
        else if (k == "fa") v.fa = f;
        else if (k == "vk") v.vk = f;
        else if (k == "sd") v.sd = f;
        else if (k == "ys") v.ys = f;
        else if (k == "yw") v.yw = f;
        else if (k == "yr") v.yr = f;
        else if (k == "yp") v.yp = f;
        else if (k == "ye") v.ye = f;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return v;
}
// ============================================================================
// 解码侧图层缓存 (#2746): 原始像素 + 未应用调色参数数值 → 主线程GPU逐层起效
// 解码线程写(无GL), 渲染线程读(shared_ptr零拷贝); LRU按总字节上限淘汰
// ============================================================================
namespace {
struct FcpCacheEntry {
    std::shared_ptr<FcpLayerSet> set;
    size_t bytes = 0;
    uint64_t seq = 0;
};
std::mutex s_fcpCacheMu;
std::unordered_map<std::string, FcpCacheEntry> s_fcpCache;
uint64_t s_fcpCacheSeq = 0;
uint64_t s_fcpCacheGen = 0;   // (#2834) 登记代数
size_t s_fcpCacheBytes = 0;
constexpr size_t kFcpCacheCapBytes = 96ull * 1024 * 1024;

// (#2834) 内容哈希: 8字节字全量FNV(131MB层≈16M次≈20ms, 解码本为秒级)。
// 抽样会漏检局部笔画改动, 故不抽样。
static uint64_t sigHash(const void* p, size_t n) {
    uint64_t h = 1469598205ull;
    const uint8_t* b = (const uint8_t*)p;
    if (!b || n == 0) return h ^ 0x9e3779b97f4a7c15ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        std::memcpy(&v, b + i, 8);
        h ^= v; h *= 109951162777ull;
    }
    for (; i < n; i++) { h ^= b[i]; h *= 109951162777ull; }
    h ^= (uint64_t)n; h *= 109951162777ull;
    return h;
}

// 参数数值签名(FcpAdjustVals仅float字段) — 变化即重算GPU合成
static uint64_t adjFingerprint(const FcpAdjustVals& a) {
    uint64_t h = 1469598205ull;
    const float* p = reinterpret_cast<const float*>(&a);
    for (size_t i = 0; i < sizeof(FcpAdjustVals) / sizeof(float); i++) {
        uint32_t bits;
        std::memcpy(&bits, &p[i], 4);
        h ^= bits;
        h *= 109951162777ull;
    }
    return h;
}
}

void cacheFcpLayersRaw(const std::string& path, int canvasW, int canvasH,
                       std::vector<FcpLayerRaw> layers,
                       const FcpCanvasOrient* orient) {
    auto set = std::make_shared<FcpLayerSet>();
    set->canvasW = canvasW;
    set->canvasH = canvasH;
    if (orient) set->canvas = *orient;   // (#2957) 画布旋转/翻转标记随缓存登记
    uint64_t fp = 0;
    uint64_t sig = 0;   // (#2834) 内容签名(像素/蒙版/曲线/样式/几何)
    size_t bytes = 0;
    sig ^= (uint64_t)canvasW * 104729ull ^ (uint64_t)canvasH * 65521ull;
    sig *= 109951162777ull;
    for (const auto& r : layers) {
        bytes += r.rgba.size();
        bytes += r.eraseMask.size();   // (#2749) 线框/蒙版层蒙版数据
        // (#2834) 逐层内容签名: 像素+蒙版+锚点串+样式串+属性, 编辑后必变
        sig ^= sigHash(r.rgba.data(), r.rgba.size());
        sig ^= sigHash(r.eraseMask.data(), r.eraseMask.size());
        sig ^= sigHash(r.curves.data(), r.curves.size());
        sig ^= sigHash(r.vstyles.data(), r.vstyles.size());
        sig ^= sigHash(r.fccType.data(), r.fccType.size());
        sig ^= (uint64_t)r.w * 131071ull ^ (uint64_t)r.h * 7919ull
             ^ (uint64_t)r.offX * 8209ull ^ (uint64_t)r.offY * 3301ull
             ^ (uint64_t)r.layerId * 104729ull
             ^ (uint64_t)(r.opacity * 255.f) * 65521ull
             ^ (r.visible ? 0x9e3779b97f4a7c15ull : 0)
             ^ (r.inverted ? 0xc2b2ae3d27d4eb4full : 0)
             ^ (r.vectorMode ? 0x16091dedb1ec8e6dull : 0)
             ^ (r.isAnimationFrame ? 0x25403b77f055c619ull : 0)
             // (#15235) 组归宿入签名: 帧/页分组变化(独显口径/移动换组)须让看图
             // 静态合成重建, 否则沿用旧组的画面
             ^ (uint64_t)(r.animFrameIdx + 1) * 322122547ull
             ^ (uint64_t)(r.page + 1) * 805306457ull;
        sig *= 109951162777ull;
        if (r.adj.any()) {
            uint64_t linkFp = 0;
            for (uint32_t id : r.maskLinks) {
                linkFp ^= (uint64_t)id * 7919ull;
                linkFp *= 1099511628211ull;
            }
            fp ^= adjFingerprint(r.adj)
                ^ (uint64_t)(r.offX * 131071 + r.offY * 7919)
                ^ (uint64_t)(r.opacity * 255.f) * 104729ull
                ^ linkFp;   // (#2749) 范围链接变化须触发GPU重算
        }
        // (#2749) 线框/蒙版层几何与反相纳入指纹(链接并集范围随之变化)
        // (#2750) 蒙版层内容=rgba(直通alpha=强度); 线框层内容=eraseMask
        if (r.fccType == "mask" || r.fccType == "curve" || r.fccType == "curve-text") {
            size_t contentSz = (r.fccType == "mask") ? r.rgba.size() : r.eraseMask.size();
            fp ^= (uint64_t)r.layerId * 104729ull
                ^ (uint64_t)(r.offX * 131071 + r.offY * 7919)
                ^ (uint64_t)contentSz * 65521ull
                ^ (r.inverted ? 0x9e3779b97f4a7c15ull : 0ull);
            fp *= 1099511628211ull;
        }
    }
    set->fp = fp;
    set->sig = sig;
    set->layers = std::move(layers);
    std::lock_guard<std::mutex> lk(s_fcpCacheMu);
    set->gen = ++s_fcpCacheGen;   // (#2834) 登记代数(退出编辑器交接确认已用新数据)
    auto it = s_fcpCache.find(path);
    if (it != s_fcpCache.end()) s_fcpCacheBytes -= it->second.bytes;
    FcpCacheEntry e;
    e.set = std::move(set);
    e.bytes = bytes;
    e.seq = ++s_fcpCacheSeq;
    s_fcpCacheBytes += bytes;
    s_fcpCache[path] = std::move(e);
    while (s_fcpCacheBytes > kFcpCacheCapBytes && s_fcpCache.size() > 1) {
        auto oldest = s_fcpCache.begin();
        for (auto kv = s_fcpCache.begin(); kv != s_fcpCache.end(); ++kv)
            if (kv->second.seq < oldest->second.seq) oldest = kv;
        s_fcpCacheBytes -= oldest->second.bytes;
        s_fcpCache.erase(oldest);
    }
}

// ============================================================================
// (#3075 问题1) 矢量帧动画轨道附加 — 看图矢量求值渲染
// ============================================================================
namespace {

// 帧插值(0离散/1线性/2淡入/3样条/4等速)→SMIL calcMode(0linear/1discrete/2spline/
// 3paced); 与 editor.cpp frameInterpToCalcMode 同口径(淡入=像素路径专用, 矢量按线性)
inline int vaInterpToCalcMode(int interp) {
    switch (interp) {
        case 0: return 1;
        case 3: return 2;
        case 4: return 3;
        default: return 0;
    }
}

inline std::string vaSvgHex(const uint8_t c[4]) {
    char b[16];
    snprintf(b, sizeof b, "#%02X%02X%02X", c[0], c[1], c[2]);
    return std::string(b);
}

inline std::string vaSvgNum(double v) {
    char b[32];
    snprintf(b, sizeof b, "%.6g", v);
    return std::string(b);
}

inline std::string vaSvgGpos(const float p[4]) {
    char b[96];
    snprintf(b, sizeof b, "%.4g,%.4g,%.4g,%.4g", p[0], p[1], p[2], p[3]);
    return std::string(b);
}

inline bool vaNear(double a, double b) { return std::abs(a - b) < 1e-3; }

constexpr double vaPi = 3.14159265358979323846;

// 锚点(归一化)帧间 2x3 仿射最小二乘(像素域): pk ≈ M·p0, 与 editor.cpp
// svgSolveAffine 同数学。返回 RMS 残差(px); 点数<3/法方程退化=极大值。
double vaSolveAffine(const std::vector<std::pair<float, float>>& a0,
                     const std::vector<std::pair<float, float>>& ak,
                     double cw, double ch, double out[6]) {
    const size_t n = std::min(a0.size(), ak.size());
    if (n < 3) return 1e30;
    double A[3][3] = {{0}}, bx[3] = {0}, by[3] = {0};
    for (size_t i = 0; i < n; ++i) {
        const double x = a0[i].first * cw, y = a0[i].second * ch;
        const double X = ak[i].first * cw, Y = ak[i].second * ch;
        A[0][0] += x * x; A[0][1] += x * y; A[0][2] += x;
        A[1][1] += y * y; A[1][2] += y;
        bx[0] += x * X; bx[1] += y * X; bx[2] += X;
        by[0] += x * Y; by[1] += y * Y; by[2] += Y;
    }
    A[1][0] = A[0][1]; A[2][0] = A[0][2]; A[2][1] = A[1][2]; A[2][2] = (double)n;
    auto solveRhs = [&](const double b[3], double outX[3]) -> bool {
        double m[3][4];
        for (int r = 0; r < 3; ++r) {
            m[r][0] = A[r][0]; m[r][1] = A[r][1]; m[r][2] = A[r][2]; m[r][3] = b[r];
        }
        for (int col = 0; col < 3; ++col) {
            int piv = col;
            for (int r = col + 1; r < 3; ++r)
                if (std::abs(m[r][col]) > std::abs(m[piv][col])) piv = r;
            if (std::abs(m[piv][col]) < 1e-12) return false;
            if (piv != col) for (int c = 0; c < 4; ++c) std::swap(m[col][c], m[piv][c]);
            for (int r = 0; r < 3; ++r) {
                if (r == col) continue;
                const double f = m[r][col] / m[col][col];
                for (int c = col; c < 4; ++c) m[r][c] -= f * m[col][c];
            }
        }
        for (int r = 0; r < 3; ++r) outX[r] = m[r][3] / m[r][r];
        return true;
    };
    double sx[3], sy[3];
    if (!solveRhs(bx, sx) || !solveRhs(by, sy)) return 1e30;
    out[0] = sx[0]; out[1] = sx[1]; out[2] = sx[2];
    out[3] = sy[0]; out[4] = sy[1]; out[5] = sy[2];
    double err = 0;
    for (size_t i = 0; i < n; ++i) {
        const double x = a0[i].first * cw, y = a0[i].second * ch;
        const double X = ak[i].first * cw, Y = ak[i].second * ch;
        const double dx = out[0] * x + out[1] * y + out[2] - X;
        const double dy = out[3] * x + out[4] * y + out[5] - Y;
        err += dx * dx + dy * dy;
    }
    return std::sqrt(err / (double)n);
}

} // namespace

void attachVectorFrameAnimTracks(FcpDocument& doc) {
    if (!doc.anim.enabled) return;
    // 矢量帧层清单(动画标记+SVG旁路矢量曲线); 任一矢量层已带 T token(SMIL 载体)
    // →跳过(幂等/不覆盖文档级轨道)
    std::vector<FcpLayerInfo*> animL;
    for (auto& l : doc.layers) {
        if (!l.curves.empty() && !svganim::extractAnimToken(l.curves).empty()) return;
        if (!l.isAnimationFrame) continue;
        if ((l.fccType == "curve" || l.fccType == "curve-text") &&
            l.vectorMode && !l.curves.empty())
            animL.push_back(&l);
    }
    if (animL.size() < 2) return;

    const float cw = (float)std::max(1, doc.canvasW), ch = (float)std::max(1, doc.canvasH);
    // 素材分组: inheritId 链上行到头(与编辑器 svgMaterialKeyOf 同口径; fcc 载体
    // 内 layerId=层身份, inheritId=上游层 layerId)
    std::map<uint32_t, std::vector<FcpLayerInfo*>> mats;
    int maxFrame = 0;
    for (auto* l : animL) {
        maxFrame = std::max(maxFrame, l->animFrameIdx);
        const FcpLayerInfo* cur = l;
        uint32_t key = 0;
        for (int guard = 0; cur && guard < 4096; ++guard) {
            if (cur->inheritId == 0) { key = cur->layerId; break; }
            const FcpLayerInfo* p = nullptr;
            for (auto& q : doc.layers)
                if (q.layerId != 0 && q.layerId == cur->inheritId) { p = &q; break; }
            if (!p) { key = cur->inheritId; break; }
            cur = p;
        }
        if (!key) continue;
        mats[key].push_back(l);
    }
    const int N = maxFrame + 1;
    if (N < 2) return;
    // 全局帧时长(帧号首遇层; 缺省 1/anim.fps)
    std::vector<double> frameDur(N, 0.0);
    for (auto& l : doc.layers) {
        if (!l.isAnimationFrame) continue;
        const int k = l.animFrameIdx;
        if (k >= 0 && k < N && frameDur[k] <= 0 && l.frameDurationSec > 0.f)
            frameDur[k] = l.frameDurationSec;
    }
    const double defDur = 1.0 / std::max(1.0, (double)doc.anim.fps);
    for (auto& d : frameDur) if (d <= 0) d = defDur;
    std::vector<double> Tk(N + 1, 0.0);
    for (int k = 0; k < N; ++k) Tk[k + 1] = Tk[k] + frameDur[k];
    const double D = Tk[N];
    if (D < 1e-6) return;

    int attached = 0;
    for (auto& kv : mats) {
        auto& grp = kv.second;
        std::sort(grp.begin(), grp.end(),
                  [](const FcpLayerInfo* a, const FcpLayerInfo* b) {
                      return a->animFrameIdx < b->animFrameIdx;
                  });
        // 帧 k→层(帧号首见); 宿主=首可见帧; 缺失/隐藏→显隐轨 0
        std::vector<FcpLayerInfo*> frames(N, nullptr);
        for (auto* l : grp)
            if (l->animFrameIdx >= 0 && l->animFrameIdx < N && !frames[l->animFrameIdx])
                frames[l->animFrameIdx] = l;
        int host = -1;
        for (int k = 0; k < N; ++k)
            if (frames[k] && frames[k]->visible && frames[k]->opacity > 0.f) { host = k; break; }
        if (host < 0) continue;
        FcpLayerInfo* hb = frames[host];

        // 解析宿主与各帧曲线/样式; 曲线数不一致→跳过素材(形状编辑分歧)
        std::vector<std::vector<std::pair<float, float>>> hAnc;
        std::vector<char> hRect, hInv, hOpen;
        fcp::parseFccCurvesAttr(hb->curves, hAnc, hRect, hInv, &hOpen);
        std::vector<fcp::FcpVectorStyle> hSty;
        fcp::parseFccVStyleAttr(hb->vstyles, hSty);
        const int nc = (int)hAnc.size();
        bool shapeOk = nc > 0 && (int)hSty.size() == nc;
        std::vector<std::vector<std::vector<std::pair<float, float>>>> fAnc(N);
        std::vector<std::vector<fcp::FcpVectorStyle>> fSty(N);
        for (int k = 0; k < N && shapeOk; ++k) {
            if (!frames[k] || k == host) continue;
            std::vector<char> ir, iv, io;
            fcp::parseFccCurvesAttr(frames[k]->curves, fAnc[k], ir, iv, &io);
            fcp::parseFccVStyleAttr(frames[k]->vstyles, fSty[k]);
            if ((int)fAnc[k].size() != nc || (int)fSty[k].size() != nc) shapeOk = false;
        }
        if (!shapeOk) continue;

        // 组插值/循环参数(帧级取最大; 循环=组内首遇层口径)
        int interp = 0, repeat = -1;
        for (auto* l : grp) interp = std::max(interp, l->frameInterp);
        if (!grp.empty()) repeat = grp.front()->frameRepeat;
        const int calcMode = vaInterpToCalcMode(interp);

        std::vector<svganim::Track> tracks;
        auto mkTrack = [&](const char* attr) -> svganim::Track& {
            tracks.emplace_back();
            svganim::Track& tr = tracks.back();
            tr.attribute = attr;
            tr.dur = (float)D;
            tr.repeatCount = repeat;
            tr.additive = 0;  // (#3075 问题2口径) 值轨=绝对帧状态, 恒 replace
            tr.keys.reserve((size_t)N + 1);
            return tr;
        };
        auto fillKeys = [&](svganim::Track& tr, const std::vector<std::string>& vals, int cm) {
            for (int k = 0; k < N; ++k) {
                svganim::Key key;
                key.t = (float)(Tk[k] / D);
                key.value = vals[k];
                key.calcMode = cm;
                const FcpLayerInfo* fl = frames[k];
                if (fl) {
                    memcpy(key.spline, fl->frameSpline, 4 * sizeof(float));
                } else {
                    key.spline[0] = 0; key.spline[1] = 0; key.spline[2] = 1; key.spline[3] = 1;
                }
                tr.keys.push_back(key);
            }
            svganim::Key last = tr.keys.back();
            last.t = 1.f;
            tr.keys.push_back(last);
        };

        // 显隐轨: 帧 k 缺失/隐藏→opacity 0(#3063 编辑装载 display→opacity 映射
        // 同款语义, 求值链只消费 opacity)。恒离散, 覆盖素材全部曲线。
        bool anyHidden = false;
        std::vector<std::string> ov(N, "1");
        for (int k = 0; k < N; ++k) {
            auto* l = frames[k];
            if (!l || !l->visible || l->opacity <= 0.f) { ov[k] = "0"; anyHidden = true; }
        }
        if (anyHidden) {
            svganim::Track& tr = mkTrack("opacity");
            fillKeys(tr, ov, 1);
            for (int ci = 0; ci < nc; ++ci) tr.targetCurves.push_back(ci);
        }

        // 帧 k 有效样式(缺失帧沿用最近有效; host 前向基准)
        auto effStyle = [&](int k, int ci) -> const fcp::FcpVectorStyle& {
            if (k <= host) return hSty[ci];
            for (int j = k; j > host; --j)
                if (frames[j]) return fSty[j][ci];
            return hSty[ci];
        };

        for (int ci = 0; ci < nc; ++ci) {
            if (hInv[ci] || hAnc[ci].size() < 2) continue;
            // 填充系: 渐变(任一有效帧 fill 且 c1≠c2)→双轨+端点; 否则纯色
            bool anyGrad = false;
            for (int k = 0; k < N && !anyGrad; ++k) {
                const auto& st = effStyle(k, ci);
                if (st.fill && (st.c1[0] != st.c2[0] || st.c1[1] != st.c2[1] ||
                                st.c1[2] != st.c2[2]))
                    anyGrad = true;
            }
            std::vector<std::string> c1v(N), c2v(N), fov(N), gpv(N);
            bool anyFillDiff = false, anyGposDiff = false;
            for (int k = 0; k < N; ++k) {
                const auto& st = effStyle(k, ci);
                c1v[k] = vaSvgHex(st.c1);
                c2v[k] = vaSvgHex(st.c2);
                fov[k] = vaSvgNum(st.c1[3] / 255.0);
                gpv[k] = vaSvgGpos(st.p);
                if (k > 0 && (c1v[k] != c1v[0] || c2v[k] != c2v[0] || fov[k] != fov[0]))
                    anyFillDiff = true;
                if (k > 0 && gpv[k] != gpv[0]) anyGposDiff = true;
            }
            if (anyGrad) {
                svganim::Track& t1 = mkTrack("fill-g1");
                fillKeys(t1, c1v, calcMode);
                t1.targetCurves = { ci };
                svganim::Track& t2 = mkTrack("fill-g2");
                fillKeys(t2, c2v, calcMode);
                t2.targetCurves = { ci };
                svganim::Track& tf = mkTrack("fill-opacity");
                fillKeys(tf, fov, calcMode);
                tf.targetCurves = { ci };
                if (anyGposDiff) {
                    svganim::Track& tg = mkTrack("fill-gpos");
                    fillKeys(tg, gpv, calcMode);
                    tg.targetCurves = { ci };
                }
            } else if (anyFillDiff) {
                svganim::Track& tfs = mkTrack("fill");
                fillKeys(tfs, c1v, calcMode);
                tfs.targetCurves = { ci };
                svganim::Track& tfo = mkTrack("fill-opacity");
                fillKeys(tfo, fov, calcMode);
                tfo.targetCurves = { ci };
            }
            // 描边系(SVG stop 边线跳过——编辑器同口径; 帧间有差异才生成)
            if (hSty[ci].snstops <= 0) {
                std::vector<std::string> sv(N), sov(N), scv(N);
                bool anyStrokeDiff = false;
                for (int k = 0; k < N; ++k) {
                    const auto& st = effStyle(k, ci);
                    sv[k] = vaSvgHex(st.line);
                    sov[k] = vaSvgNum(st.opacity);
                    scv[k] = vaSvgNum(st.size);
                    if (k > 0 && (sv[k] != sv[0] || sov[k] != sov[0] || scv[k] != scv[0]))
                        anyStrokeDiff = true;
                }
                if (anyStrokeDiff) {
                    svganim::Track& tsk = mkTrack("stroke");
                    fillKeys(tsk, sv, calcMode);
                    tsk.targetCurves = { ci };
                    svganim::Track& tso = mkTrack("stroke-opacity");
                    fillKeys(tso, sov, calcMode);
                    tso.targetCurves = { ci };
                    svganim::Track& tsc = mkTrack("stroke-width");
                    fillKeys(tsc, scv, calcMode);
                    tsc.targetCurves = { ci };
                }
            }
            // 几何: host=identity, 帧 k(有层)相对宿主锚点仿射; 缺失帧沿用最近
            bool affOk = true;
            std::vector<std::array<double, 6>> aff((size_t)N);
            aff[host] = {1, 0, 0, 0, 1, 0};
            for (int k = 0; k < N; ++k) {
                if (k == host) continue;
                if (!frames[k]) {
                    aff[k] = (k > 0) ? aff[k - 1] : aff[host];
                    continue;
                }
                double a[6];
                const double res = vaSolveAffine(hAnc[ci], fAnc[k][ci], cw, ch, a);
                if (res > 0.5) { affOk = false; break; }
                for (int j = 0; j < 6; ++j) aff[k][j] = a[j];
            }
            if (affOk) {
                bool anyXform = false;
                for (int k = 0; k < N; ++k)
                    if (k != host && !(vaNear(aff[k][0], 1) && vaNear(aff[k][1], 0) &&
                                       vaNear(aff[k][2], 0) && vaNear(aff[k][3], 0) &&
                                       vaNear(aff[k][4], 1) && vaNear(aff[k][5], 0)))
                        anyXform = true;
                if (anyXform) {
                    bool allTrans = true, allRot = true, allUni = true;
                    for (int k = 0; k < N; ++k) {
                        const auto& a = aff[k];
                        if (!vaNear(a[1], 0) || !vaNear(a[3], 0) ||
                            !vaNear(a[0], 1) || !vaNear(a[4], 1)) allTrans = false;
                        if (!vaNear(a[1], -a[3]) || !vaNear(a[0], a[4]) ||
                            !vaNear(a[0] * a[0] + a[3] * a[3], 1) ||
                            !vaNear(a[2], 0) || !vaNear(a[5], 0)) allRot = false;
                        if (!vaNear(a[1], 0) || !vaNear(a[3], 0) ||
                            !vaNear(a[2], 0) || !vaNear(a[5], 0) ||
                            !vaNear(a[0], a[4])) allUni = false;
                    }
                    std::vector<std::string> vals(N);
                    if (allTrans) {
                        for (int k = 0; k < N; ++k)
                            vals[k] = vaSvgNum(aff[k][2]) + "," + vaSvgNum(aff[k][5]);
                        svganim::Track& tr = mkTrack("translate");
                        fillKeys(tr, vals, calcMode);
                        tr.targetCurves = { ci };
                    } else if (allUni) {
                        for (int k = 0; k < N; ++k) vals[k] = vaSvgNum(aff[k][0]);
                        svganim::Track& tr = mkTrack("scale");
                        fillKeys(tr, vals, calcMode);
                        tr.targetCurves = { ci };
                    } else if (allRot) {
                        for (int k = 0; k < N; ++k)
                            vals[k] = vaSvgNum(std::atan2(aff[k][3], aff[k][0]) * 180.0 / vaPi);
                        svganim::Track& tr = mkTrack("rotate");
                        fillKeys(tr, vals, calcMode);
                        tr.targetCurves = { ci };
                    } else {
                        // 复合: translate→rotate→scale 三条 additive sum 轨(SMIL
                        // 应用序 T·R·S 后乘, 与编辑器导出同构)
                        std::vector<std::string> vt(N), vr(N), vs(N);
                        for (int k = 0; k < N; ++k) {
                            const auto& a = aff[k];
                            const double theta = std::atan2(a[3], a[0]);
                            const double sxk = std::hypot(a[0], a[3]);
                            const double syk = a[4] * std::cos(theta) - a[1] * std::sin(theta);
                            vt[k] = vaSvgNum(a[2]) + "," + vaSvgNum(a[5]);
                            vr[k] = vaSvgNum(theta * 180.0 / vaPi);
                            vs[k] = vaSvgNum(sxk) + "," + vaSvgNum(syk);
                        }
                        svganim::Track& tt = mkTrack("translate");
                        fillKeys(tt, vt, calcMode);
                        tt.targetCurves = { ci };
                        tt.additive = 1;
                        svganim::Track& trt = mkTrack("rotate");
                        fillKeys(trt, vr, calcMode);
                        trt.targetCurves = { ci };
                        trt.additive = 1;
                        svganim::Track& tsc = mkTrack("scale");
                        fillKeys(tsc, vs, calcMode);
                        tsc.targetCurves = { ci };
                        tsc.additive = 1;
                    }
                }
            }
        }
        if (tracks.empty()) continue;
        // T token 载荷拼宿主层 curves 尾(仅内存缓存态, 不落盘)
        const std::string payload = svganim::encodeAnimPayload(tracks);
        hb->curves += fcp::encodeSvgSrcToken(payload, 'T');
        attached++;
    }
    if (attached > 0)
        dbgPrint("[fcp] 矢量帧动画轨道附加: %d 素材组(看图矢量求值渲染)\n", attached);
}


void cacheFcpLayers(const std::string& path, FcpDocument& doc) {
    std::vector<FcpLayerRaw> raws;
    raws.reserve(doc.layers.size());
    for (auto& l : doc.layers) {
        FcpLayerRaw r;
        r.w = l.w; r.h = l.h;
        // (#3046) 有效摆放=x/y摆放+fcc_off偏移(四舍五入); 看图渲染链单偏移口径零改动
        r.offX = l.offX + (int)std::lroundf(l.fccOffX);
        r.offY = l.offY + (int)std::lroundf(l.fccOffY);
        r.opacity = l.opacity; r.visible = l.visible;
        r.fccType = l.fccType; r.isAnimationFrame = l.isAnimationFrame;
        r.animFrameIdx = l.animFrameIdx;   // (#2974) 帧归宿(看图静态渲染当前帧组判定)
        r.page = l.page;                   // (#15235) 页归宿(看图静态渲染当前页组过滤)
        r.rgba = std::move(l.rgba);   // 原始像素移入缓存(未应用效果)
        r.adj = parseAdjustStr(l.adjustStr);
        // (#2749) 调色范围链接 + mask/curve层蒙版数据(看图侧GPU范围合成用)
        r.maskLinks = l.maskLinks;
        r.layerId = l.layerId;
        if (l.fccType == "mask" || l.fccType == "curve" || l.fccType == "curve-text")
            r.eraseMask = std::move(l.eraseMask);
        r.inverted = l.inverted;
        r.curves = l.curves;   // (#2778) 锚点串: 看图侧统一锚点实时光栅化
        r.vstyles = l.vstyles;           // (#2820) 矢量样式串
        r.vectorMode = l.vectorMode;     // (#2820) 矢量图标记
        raws.push_back(std::move(r));
    }
    cacheFcpLayersRaw(path, doc.canvasW, doc.canvasH, std::move(raws), &doc.canvas);
}

// (#2778) parseFccCurvesAttr / (#2820) parseFccVStyleAttr / formatFccVStyle /
// A2 token编解码 → 已迁至 compat.cpp（#2859 P5 单测直测；声明见 fcp_str.h）


void invalidateFcpLayerCache(const std::string& path) {
    std::lock_guard<std::mutex> lk(s_fcpCacheMu);
    auto it = s_fcpCache.find(path);
    if (it == s_fcpCache.end()) return;
    s_fcpCacheBytes -= it->second.bytes;
    s_fcpCache.erase(it);
}

uint64_t fcpCacheGeneration() {
    std::lock_guard<std::mutex> lk(s_fcpCacheMu);
    return s_fcpCacheGen;
}

bool getCachedFcpLayers(const std::string& path, std::shared_ptr<const FcpLayerSet>& out) {
    std::lock_guard<std::mutex> lk(s_fcpCacheMu);
    auto it = s_fcpCache.find(path);
    if (it == s_fcpCache.end()) return false;
    it->second.seq = ++s_fcpCacheSeq;   // 命中刷新LRU序
    out = it->second.set;
    return true;
}

// ============================================================================
// FCP 合成（normal层 alpha over; mask/curve层不参与输出像素）
// 与 image_decoder.cpp ora 合成语义一致
// applyEffects=false: 原始像素(看图侧 GPU 逐层起效, 不在此计算效果)
// applyEffects=true: (#2790) 无GPU路径(缩略图/内嵌缩略图/内嵌封面)按图层
//   fcc_adjust 走 CPU 效果链, fcc_adjust_mask 范围链接按线框/蒙版并集混合
// ============================================================================
bool compositeFcp(const FcpDocument& doc, std::vector<uint8_t>& outRGBA, bool applyEffects) {
    if (!doc.loaded || doc.canvasW <= 0 || doc.canvasH <= 0) return false;
    outRGBA.assign((size_t)doc.canvasW * doc.canvasH * 4, 0);
    uint8_t* dst = outRGBA.data();
    int cw = doc.canvasW, chh = doc.canvasH;

    // (#15235风主令) 静态合成(看图/缩略图)=「当前组」画面: 把栈序首个帧组与首个
    // 页组视为可见后合成, 其他帧/页面一律不处理(旧=仅过滤帧组, 页组全部叠加 =
    // 多页工程看图重影/错乱)。公共背景层恒参与; 子层 visible 照常生效。
    // 动画播放由 FcpAnimPlayer 按"背景+单帧"逐帧合成(不受本过滤影响)。
    const FcpCurGroups curG = fcpStaticCurGroups(doc.layers);

    // 无GPU合成: 图层调色参数解析一次复用 + 收集被引用的范围来源层(线框/蒙版)
    std::vector<fcp::FcpAdjustVals> adjVals;
    std::vector<uint8_t> rangeMask;   // 画布空间覆盖字节(空=不限制范围)
    if (applyEffects) {
        adjVals.reserve(doc.layers.size());
        std::unordered_set<uint32_t> usedIds;
        bool needMask = false;
        for (const auto& l : doc.layers) {
            fcp::FcpAdjustVals v = fcp::parseAdjustStr(l.adjustStr);
            adjVals.push_back(v);
            if (v.any() && !l.maskLinks.empty() && !fcpStaticOtherGroup(l, curG)) {
                needMask = true;
                for (uint32_t id : l.maskLinks) usedIds.insert(id);
            }
        }
        if (needMask) {
            std::vector<fxcpu::RangeSource> refs;
            for (const auto& l : doc.layers) {   // (#2759/#13506) 隐藏层照常参与并集
                if (l.layerId == 0 || usedIds.find(l.layerId) == usedIds.end()) continue;
                if (l.fccType != "mask" && l.fccType != "curve" && l.fccType != "curve-text") continue;
                if (fcpStaticOtherGroup(l, curG)) continue;   // (#15235) 其他组范围源不参与
                fxcpu::RangeSource rs;
                rs.fccType = l.fccType;
                rs.w = l.w; rs.h = l.h;
                rs.offX = l.offX + (int)std::lroundf(l.fccOffX);   // (#3046) 有效摆放含offset
                rs.offY = l.offY + (int)std::lroundf(l.fccOffY);
                rs.inverted = (l.fccType != "mask") && l.inverted;  // 蒙版层不反相(同GPU口径)
                rs.curves = l.curves;
                rs.eraseMask = &l.eraseMask;
                rs.rgba = &l.rgba;
                rs.vectorMode = l.vectorMode;   // (#2921) 矢量图线框层=rgba alpha隐式蒙版
                refs.push_back(std::move(rs));
            }
            fxcpu::buildRangeMask(refs, cw, chh, rangeMask);
        }
    }

    for (size_t li = 0; li < doc.layers.size(); li++) {
        const auto& layer = doc.layers[li];
        // (#15159-3风主令) 动画标记关闭的帧组层: 不参与任何渲染(播放/静态合成/缩略图)
        if (!layer.isAnimationFrame && layer.animFrameIdx >= 0) continue;
        // (#15235风主令) 非当前帧组/页组 = 整组不处理(当前组视为可见)
        if (fcpStaticOtherGroup(layer, curG)) continue;
        // (#15235) 子层 visible 统一生效: #15184起组显示只改组级集合不再写子层
        // visible, 旧"帧层不受visible过滤"(独显落盘hidden的补丁)废除
        if (!layer.visible) continue;
        if (layer.opacity <= 0.f) continue;
        // (#2820/#13997) 矢量图线框层以保存的渲染像素参与合成(缩略图/无GPU路径);
        // 非矢量线框层仅限制编辑范围, 不产出像素
        const bool vecPix = ((layer.fccType == "curve" || layer.fccType == "curve-text")
                             && layer.vectorMode
                             && layer.rgba.size() >= (size_t)layer.w * layer.h * 4);
        if (!vecPix && (layer.fccType == "curve" || layer.fccType == "curve-text")) continue;
        if (layer.w <= 0 || layer.h <= 0) continue;
        // (#2923) 惰性层(空rgba: 非显示页文本层/惰性背景)无像素产出, 跳过合成 —
        // 数据源在 textboxes/页背景poll, 下方 src/effectChain 假定满尺寸缓冲, 空则越界
        if (!vecPix && layer.rgba.size() < (size_t)layer.w * layer.h * 4) continue;

        if (layer.fccType == "mask") {
            // 蒙版层只限编辑范围, 不参与输出像素(#2734语义纠正)
            continue;
        }

        // normal: alpha over (非预乘, 与 image_decoder.cpp ora 合成一致)
        // 起效来源: applyEffects时=CPU效果链结果(范围外回退基线像素),
        // 否则=图层原始像素(效果由GPU渲染侧完成 #2746)
        const FcpAdjustVals adj = applyEffects ? adjVals[li] : fcp::FcpAdjustVals{};
        std::vector<uint8_t> eff;
        const uint8_t* src = layer.rgba.data();
        if (applyEffects && adj.any()) {
            eff.resize((size_t)layer.w * layer.h * 4);
            fxcpu::applyEffectChain(layer.rgba.data(), eff.data(), layer.w, layer.h, adj);
            if (!layer.maskLinks.empty() && !rangeMask.empty()) {
                // (#2749/#2790) 调色范围: dst = lerp(基线, 效果, 覆盖强度) — adjustMaskBlendPass语义
                // 范围外必须回退基线像素(旧实现只在m>0时写→范围外残留效果=全图被压暗)
                int ox = layer.offX + (int)std::lroundf(layer.fccOffX),   // (#3046) 有效摆放含offset
            oy = layer.offY + (int)std::lroundf(layer.fccOffY);
                uint8_t* e = eff.data();
                const uint8_t* b = layer.rgba.data();
                for (int y = 0; y < layer.h; y++) {
                    int cy = y + oy;
                    if (cy < 0 || cy >= chh) continue;
                    size_t rowOff = (size_t)y * layer.w;
                    for (int x = 0; x < layer.w; x++) {
                        int cx = x + ox;
                        float m = (cx >= 0 && cx < cw) ? rangeMask[(size_t)cy * cw + cx] / 255.f : 0.f;
                        size_t i = (rowOff + x) * 4;
                        for (int c = 0; c < 4; c++) {
                            float bv = b[i + c], ev = e[i + c];
                            e[i + c] = (uint8_t)(bv + (ev - bv) * m + 0.5f);
                        }
                    }
                }
            }
            src = eff.data();
        }
        int ox = layer.offX + (int)std::lroundf(layer.fccOffX),   // (#3046) 有效摆放含offset
            oy = layer.offY + (int)std::lroundf(layer.fccOffY);
        int sx = std::max(0, -ox), ex = std::min(layer.w, cw - ox);
        int sy = std::max(0, -oy), ey = std::min(layer.h, chh - oy);
        for (int y = sy; y < ey; y++) {
            int cy = y + oy;
            const uint8_t* srow = src + (size_t)y * layer.w * 4;
            uint8_t* drow = dst + (size_t)cy * cw * 4;
            for (int x = sx; x < ex; x++) {
                const uint8_t* s = srow + (size_t)x * 4;
                uint8_t* d = drow + (size_t)(x + ox) * 4;
                float sa = (s[3] / 255.f) * layer.opacity;
                if (sa <= 0.f) continue;
                float da = d[3] / 255.f;
                float outA = sa + da * (1.f - sa);
                if (outA < 1e-6f) continue;
                float invOutA = 1.f / outA;
                for (int c = 0; c < 3; c++) {
                    float sv = s[c] / 255.f;
                    float dv = d[c] / 255.f;
                    d[c] = (uint8_t)std::clamp((sv * sa + dv * da * (1.f - sa)) * invOutA * 255.f, 0.f, 255.f);
                }
                d[3] = (uint8_t)std::clamp(outA * 255.f, 0.f, 255.f);
            }
        }
    }
    return true;
}

// ============================================================================
// FCP 条目构建（保存）
// ============================================================================
bool buildFcpEntries(int canvasW, int canvasH,
                      const std::vector<FcpLayerInfo>& layers,
                      const std::string& metaJson,
                      FcpAppendEntryFn append, void* userData,
                      float webpQuality,
                      void (*progress)(float, void*),
                      void* progressUser,
                      const FcpAnimSettings* anim,
                      const std::vector<FcpMetadataItem>& metaItems,
                      float frameQuality,
                      const FcpCanvasOrient* orient,
                      const std::string& historyJson,
                      const crypto::DocSecurity* sec,
                      const std::string& keyPath) {
    if (canvasW <= 0 || canvasH <= 0 || layers.empty()) return false;

    // (#3038) 加密策略准备: cryptoOn=安全头有效且含加密/只读特性(写security.bin
    // + fcc_version=2)。fullEnc要求会话已解锁主槽(编辑器设密码时必缓存)。
    const bool cryptoOn = sec && (sec->fullEnc || sec->readOnly || !sec->slots.empty());
    uint8_t masterKey[crypto::kKeyLen] = {};
    if (cryptoOn && sec->fullEnc && !crypto::sessionKeyFor(keyPath, 0, masterKey)) {
        dbgPrint("[fcp] 保存拒绝: 全加密但会话无主密钥: %s\n", keyPath.c_str());
        return false;
    }
    bool encFailed = false;
    // 发射前按槽加密负载(已FCE透传不重复加密; slot<0=明文)
    auto encryptPayload = [&](std::vector<uint8_t>& payload, int slot) {
        if (slot < 0 || crypto::isEncryptedPayload(payload.data(), payload.size())) return;
        uint8_t key[crypto::kKeyLen];
        if (slot == 0) memcpy(key, masterKey, crypto::kKeyLen);
        else if (!crypto::sessionKeyFor(keyPath, slot, key)) { encFailed = true; return; }
        payload = crypto::encryptEntryPayload(key, slot, payload.data(), payload.size());
        if (payload.empty()) encFailed = true;
    };
    // 图层条目槽: 全加密统辖=主槽; 否则按层fcc_enc槽(>0)
    auto layerSlotOf = [&](const FcpLayerInfo& l) -> int {
        if (!cryptoOn) return -1;
        if (sec->fullEnc) return 0;
        return l.encSlot > 0 ? l.encSlot : -1;
    };

    auto emit = [&](FcpOutEntry e, int slot = -1) {
        encryptPayload(e.data, slot);
        e.crc32_val = fcpCrc32(e.data.data(), e.data.size());
        append(std::move(e), userData);
    };
    // (#2923) 惰性层共享blank条目: 空rgba文本层(数据源在fcc_textboxes)保留层
    // 条目引用 data/blank.png(与插件saveFcpProject needBlank机制同构)
    bool needBlank = false;

    // 1. mimetype（必须第一个）
    {
        FcpOutEntry e;
        e.name = "mimetype";
        e.data.assign(kMimetype, kMimetype + strlen(kMimetype));
        emit(std::move(e));   // 明文(#3038: mimetype恒明文供格式识别)
    }

    // 1.5 (#3038) 文档安全头 security.bin(明文条目: 无密码也能探测加密体系/版本)
    if (cryptoOn) {
        FcpOutEntry e;
        e.name = crypto::kSecurityEntry;
        crypto::buildSecurity(*sec, e.data);
        emit(std::move(e));
    }

    // (#3038) 加密动画序列锁定透传预扫描: 引用anim序列条目且encLocked的层存在 →
    // 序列条目密文原样透传一次(不解包重组), 全部帧层引用原条目名+fcc_enc。
    bool lockedSeqPass = false;
    std::string lockedSeqName;
    std::vector<uint8_t> lockedSeqCipher;
    int lockedSeqSlot = -1;
    for (const auto& l : layers) {
        if (!l.encLocked || l.rawEntry.empty() || !crypto::isEncryptedPayload(l.rawEntry.data(), l.rawEntry.size())) continue;
        if (l.src != kAnimSeqEntry && l.src != kAnimSeqEntryAvif) continue;
        lockedSeqPass = true;
        lockedSeqName = l.src;
        lockedSeqCipher = l.rawEntry;
        lockedSeqSlot = cryptoOn && sec->fullEnc ? 0 : l.encSlot;
        break;
    }
    if (lockedSeqPass) {
        FcpOutEntry e;
        e.name = lockedSeqName;
        e.data = lockedSeqCipher;   // FCE密文透传(emit内不重复加密)
        emit(std::move(e), lockedSeqSlot);
    }

    // 2. 动画帧图层 → 单个 AVIF 序列 (data/anim.avif, AV1跨帧压缩)
    // 按图层顺序(bottom-up)中的动画帧出现序分配帧号
    // 仅动画模式(anim.enabled)时打包序列 — 非动画fcp(如展开GIF的静态编辑文件)
    // 动画帧图层单独编码, 避免看图模式静态合成时叠加所有帧
    bool hasAnim = false;
    int seqW = 0, seqH = 0; // 序列帧尺寸(与inSeq判定一致)
    // 记录每层是否已打包进序列 — inSeq判定不能用 l.w==seqW
    // (画布化staging快照的层原始尺寸≠画布, 尺寸判定必误判 → 帧层重复
    //  独立编码: 体积翻倍+跨帧压缩失效)
    std::vector<bool> packedInSeq(layers.size(), false);
    std::string seqEntryUsed; // 实际序列条目名(anim.webp/anim.avif回退)
    int seqSlot = -1;         // (#3038) 明文序列打包采用的加密槽
    if (anim && anim->enabled && !lockedSeqPass) {   // (#3038) 序列密文透传时不重组
        // (#2974) 帧组打包: 帧画面=帧组(animFrameIdx相同的层集合)。序列条目=
        // 帧号连续前缀中"恰1个纯像素层"的帧组(序列帧idx=帧号, 逐字节兼容旧格式
        // 每帧1层); 首个多层帧组(用户帧内分层)终止序列, 其后帧组全独立编码
        // (每层带fcc_anim_idx=帧号)。帧时长=帧组首层值(帧级属性组内同值)。
        std::map<int, std::vector<size_t>> frameGroups;   // 帧号→层索引(栈序)
        for (size_t pi = 0; pi < layers.size(); pi++) {
            const auto& l = layers[pi];
            if (!l.isAnimationFrame) continue;
            frameGroups[l.animFrameIdx].push_back(pi);
        }
        std::vector<const uint8_t*> fptrs;
        std::vector<double> durs;
        // 帧层尺寸≠画布(GIF多分辨率帧导入) → 画布化快照(透明填充,
        // offX/offY左上角放置), 序列帧统一为画布尺寸 — 与播放/预览语义一致
        std::vector<std::vector<uint8_t>> staging;
        int nextSeqFrame = 0;   // 期望的下一连续帧号(序列前缀推进)
        for (const auto& kv : frameGroups) {          // map有序=帧号升序
            if (kv.first != nextSeqFrame) break;      // 帧号不连续=序列终止
            if (kv.second.size() != 1) break;         // 多层帧组=序列终止
            const auto& l = layers[kv.second[0]];
            if (l.w <= 0 || l.h <= 0) break;
            if ((size_t)l.w * l.h * 4 > l.rgba.size()) break;
            if (l.w == canvasW && l.h == canvasH && l.offX == 0 && l.offY == 0) {
                fptrs.push_back(l.rgba.data()); // 常见快路径
            } else {
                std::vector<uint8_t> snap((size_t)canvasW * canvasH * 4, 0);
                int dX0 = std::max(0, l.offX), dY0 = std::max(0, l.offY);
                int dX1 = std::min(canvasW, l.offX + l.w);
                int dY1 = std::min(canvasH, l.offY + l.h);
                for (int y = dY0; y < dY1; y++) {
                    const uint8_t* s = l.rgba.data() +
                        ((size_t)(y - l.offY) * l.w + (size_t)dX0) * 4;
                    uint8_t* d = snap.data() + ((size_t)y * canvasW + (size_t)dX0) * 4;
                    memcpy(d, s, (size_t)(dX1 - dX0) * 4);
                }
                fptrs.push_back(snap.data());
                staging.push_back(std::move(snap)); // 保持所有权到编码完成
            }
            durs.push_back(l.frameDurationSec > 0 ? l.frameDurationSec : 0.1);
            packedInSeq[kv.second[0]] = true; // 记录已打包(与stack.xml引用顺序一致)
            // (#3038) 序列条目加密槽: fullEnc统辖=主槽; 否则首个带fcc_enc的打包层槽
            if (cryptoOn && seqSlot < 0)
                seqSlot = sec->fullEnc ? 0 : (l.encSlot > 0 ? l.encSlot : -1);
            nextSeqFrame++;
        }
        if (!fptrs.empty()) {
            // 序列默认 WebP 动画(data/anim.webp, 有损q95 exact);
            // WebP失败回退AVIF序列(跨帧压缩更小, 保留旧管线)
            // frameQuality=动画帧序列专属质量(负值=跟随webpQuality)
            float fq = frameQuality > 0 ? frameQuality : webpQuality;
            const char* seqName = kAnimSeqEntry; // data/anim.webp
            auto seq = encodeWebpAnimSequence(fptrs, durs, canvasW, canvasH, fq);
            if (seq.empty()) {
                // keyframeInterval=0: libavif自动GOP(真视频压缩, 帧间预测)
                seq = avifc::encodeAnimFrames(fptrs, durs, canvasW, canvasH,
                                              (int)fq, false, 8, 0);
                if (!seq.empty())
                    seqName = kAnimSeqEntryAvif; // data/anim.avif(回退)
            }
            if (!seq.empty()) {
                FcpOutEntry e;
                e.name = seqName;
                e.data = std::move(seq);
                emit(std::move(e), seqSlot);   // (#3038) 序列按槽加密(fullEnc=0/首层槽)
                hasAnim = true;
                seqEntryUsed = seqName; // stack.xml引用按实际条目名
                seqW = canvasW;
                seqH = canvasH;
            } else {
                dbgPrint("[fcp] 警告: 动画序列编码失败, 动画帧将单独压缩\n");
            }
        }
    }

    // 3. 图层编码 + stack.xml
    // P7: 根元素恒写 fcc_version（读端缺失按 v1，未知更高版本只读降级；
    // 单一定义点 src/compat.h）。(#3038) 加密特性启用 → 写v2(kFcpFormatVersionEnc):
    // security.bin/FCE条目/fcc_enc属v2格式, 旧版宿主(上限1)据此只读防破坏性重写。
    std::string stackXml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    stackXml += "<image w=\"" + std::to_string(canvasW) + "\" h=\"" + std::to_string(canvasH) + "\"";
    stackXml += " fcc_version=\"" + std::to_string(cryptoOn ? compat::kFcpFormatVersionEnc
                                                            : compat::kFcpFormatVersion) + "\"";
    // (#2957) 画布旋转/翻转标记(非默认才写; 读取端缺失=默认, 旧档零兼容)
    if (orient && !orient->isDefault()) {
        stackXml += " fcc_canvas_rot=\"" + std::to_string(orient->rot) + "\"";
        if (orient->flipH) stackXml += " fcc_canvas_flip_h=\"1\"";
        if (orient->flipV) stackXml += " fcc_canvas_flip_v=\"1\"";
    }
    if (anim && anim->enabled) {
        char abuf[96];
        snprintf(abuf, sizeof(abuf), " fcc_anim=\"1\" fcc_fps=\"%.3f\" fcc_interp=\"%d\"",
                 anim->fps, anim->interpolation);
        stackXml += abuf;
    }
    stackXml += ">\n  <stack>\n";

    int total = (int)layers.size() + 2;
    int done = 0;
    for (size_t i = 0; i < layers.size(); i++) {
        const auto& l = layers[i];
        // (#2955) 惰性层透传: 图层数据未载入编辑器(多页工程非显示页) → 源工程
        // 条目字节原样写入新工程(未编辑=字节级一致, 不重编码不丢数据); 属性仍
        // 从当前层状态生成(用户可能改过 visible/locked/name 等元数据)。不走
        // w/h 判定(惰性 pdfImage 层尺寸=占位值)与像素编码路径。
        if (!l.rawEntry.empty()) {
            // (#3038) 锁定加密序列层: 条目已透传(lockedSeqPass), 只写引用标签,
            // 不重复发射密文副本; src保持原序列条目名。
            const bool seqRefPass = l.encLocked && !lockedSeqCipher.empty() &&
                                    crypto::isEncryptedPayload(l.rawEntry.data(), l.rawEntry.size()) &&
                                    !lockedSeqName.empty();
            const char* ext = "png";
            if (avifc::isAvifData(l.rawEntry.data(), l.rawEntry.size())) ext = "avif";
            else if (l.rawEntry.size() > 12 && !memcmp(l.rawEntry.data(), "RIFF", 4) &&
                     !memcmp(l.rawEntry.data() + 8, "WEBP", 4)) ext = "webp";
            else if (crypto::isEncryptedPayload(l.rawEntry.data(), l.rawEntry.size())) ext = "enc";   // (#3038)
            std::string layerFile = seqRefPass ? lockedSeqName
                                               : "data/layer" + std::to_string(i) + "." + ext;
            {
                FcpOutEntry e;
                e.name = layerFile;
                e.data = l.rawEntry;
                // 序列引用层密文已发射一次(首层), 其余引用层只写标签
                if (!seqRefPass || layerFile != lockedSeqName)
                    emit(std::move(e), seqRefPass ? lockedSeqSlot : layerSlotOf(l));
            }
            std::string fccType = l.fccType.empty() ? "normal" : l.fccType;
            stackXml += "    <layer src=\"" + layerFile + "\" name=\"" + l.name + "\"";
            stackXml += " fcc_type=\"" + fccType + "\"";
            if (!l.visible) stackXml += " visibility=\"hidden\"";
            stackXml += std::string(" fcc_locked=\"") + (l.locked ? "1" : "0") + "\"";
            // (#3038) 加密槽属性(读取侧按槽解锁; fullEnc档条目经主槽统辖仍写槽0)
            {
                int slotW = seqRefPass ? lockedSeqSlot : layerSlotOf(l);
                if (slotW > 0) stackXml += " fcc_enc=\"" + std::to_string(slotW) + "\"";
            }
            stackXml += std::string(" fcc_layer_id=\"") + std::to_string(l.layerId) + "\"";
            if (l.inheritId > 0)   // (#3052) 继承目标(仅>0写, 旧档无属性零兼容)
                stackXml += " fcc_inherit=\"" + std::to_string(l.inheritId) + "\"";
            if (l.page >= 0) stackXml += " fcc_page=\"" + std::to_string(l.page) + "\"";
            if (!l.curves.empty()) stackXml += " fcc_curves=\"" + l.curves + "\"";
            if (!l.textboxes.empty()) stackXml += " fcc_textboxes=\"" + l.textboxes + "\"";
            if (!l.objIdx.empty()) stackXml += " fcc_objidx=\"" + l.objIdx + "\"";
            if (!l.objSegs.empty()) stackXml += " fcc_objsegs=\"" + l.objSegs + "\"";   // (#2968)
            if (l.vectorMode) stackXml += " fcc_vector=\"1\"";
            if (!l.vstyles.empty()) stackXml += " fcc_vstyle=\"" + l.vstyles + "\"";
            if (!l.adjustStr.empty()) stackXml += " fcc_adjust=\"" + l.adjustStr + "\"";
            if (!l.adjustMaskStr.empty()) stackXml += " fcc_adjust_mask=\"" + l.adjustMaskStr + "\"";
            if (l.inverted) stackXml += " fcc_mask_invert=\"1\"";
            char buf[128];
            snprintf(buf, sizeof(buf), " opacity=\"%.2f\" x=\"%d\" y=\"%d\"",
                     l.opacity, l.offX, l.offY);
            stackXml += buf;
            stackXml += compat::formatFccOffAttrs(l.fccOffX, l.fccOffY);   // (#3046)
            if (l.image) {
                stackXml += " fcc_img=\"1\"";
                if (!l.imgHash.empty()) stackXml += " fcc_img_h=\"" + l.imgHash + "\"";
                if (!l.imgBbox.empty()) stackXml += " fcc_img_bbox=\"" + l.imgBbox + "\"";
                if (!l.imgMat.empty()) stackXml += " fcc_img_m=\"" + l.imgMat + "\"";
                if (l.imgEdited) stackXml += " fcc_img_edit=\"1\"";
            }
            if (l.image || l.scaleX != 1.f || l.scaleY != 1.f || l.rotation != 0.f) {
                snprintf(buf, sizeof(buf),
                         " fcc_scale_x=\"%.9g\" fcc_scale_y=\"%.9g\" fcc_rotation=\"%.9g\"",
                         l.scaleX, l.scaleY, l.rotation);
                stackXml += buf;
            }
            stackXml += "/>\n";
            done++;
            if (progress) progress((float)done / total * 0.7f, progressUser);
            continue;
        }
        if (l.w <= 0 || l.h <= 0) continue;
        bool blankRef = false;   // (#2923) 本层走共享blank条目(空rgba惰性文本层)

        // 动画帧图层: 像素已在 data/anim.avif 序列中, 只写 stack.xml 引用
        // inSeq判定=打包循环记录的packedInSeq(尺寸判定对画布化
        // staging层必误判→重复独立编码); 不在序列中的帧单独编码
        // (#2974) fcc_anim_idx=帧号(l.animFrameIdx, 帧组归属); 序列帧idx=帧号
        // 连续前缀(序列打包段保证一致)
        if (l.isAnimationFrame && hasAnim) {
            bool inSeq = i < packedInSeq.size() && packedInSeq[i];
            if (inSeq) {
                std::string fccType = l.fccType.empty() ? "normal" : l.fccType;
                char buf[256];
                snprintf(buf, sizeof(buf),
                         "    <layer src=\"%s\" name=\"%s\" fcc_type=\"%s\""
                         " fcc_anim_frame=\"1\" fcc_anim_idx=\"%d\" fcc_frame_dur=\"%d\""
                         " fcc_frame_interp=\"%d\"",
                         seqEntryUsed.c_str(), l.name.c_str(), fccType.c_str(), l.animFrameIdx,
                         (int)(l.frameDurationSec * 1000.0 + 0.5), l.frameInterp);
                std::string tag = buf;
                // (#3067 F5) SMIL参数集持久化(旧档缺省=默认值零膨胀):
                // 样条(样条模式或有非默认分量才写, %.9g无损往返)/循环次数/叠加
                if (l.frameInterp == 3 || l.frameSpline[0] != 0.f || l.frameSpline[1] != 0.f ||
                    l.frameSpline[2] != 1.f || l.frameSpline[3] != 1.f) {
                    char sbuf[96];
                    snprintf(sbuf, sizeof(sbuf),
                             " fcc_frame_spline=\"%.9g %.9g %.9g %.9g\"",
                             l.frameSpline[0], l.frameSpline[1],
                             l.frameSpline[2], l.frameSpline[3]);
                    tag += sbuf;
                }
                if (l.frameRepeat != -1)
                    tag += " fcc_frame_repeat=\"" + std::to_string(l.frameRepeat) + "\"";
                if (l.frameAdditive != 0)
                    tag += " fcc_frame_additive=\"1\"";
                if (!l.visible) tag += " visibility=\"hidden\"";
                tag += std::string(" fcc_locked=\"") + (l.locked ? "1" : "0") + "\"";
                // (#3038) 序列引用层加密槽属性(与序列条目实际加密槽一致)
                if (seqSlot > 0) tag += " fcc_enc=\"" + std::to_string(seqSlot) + "\"";
                if (l.page >= 0) tag += " fcc_page=\"" + std::to_string(l.page) + "\"";   // (#2944)
                if (!l.curves.empty()) tag += " fcc_curves=\"" + l.curves + "\"";
                if (!l.textboxes.empty()) tag += " fcc_textboxes=\"" + l.textboxes + "\"";   // (#2947)
                if (!l.objIdx.empty()) tag += " fcc_objidx=\"" + l.objIdx + "\"";   // (#2952 D3/R4)
                if (!l.objSegs.empty()) tag += " fcc_objsegs=\"" + l.objSegs + "\"";   // (#2968)
        // (#2820/#13997) 矢量图模式: 标记 + 每线框样式串
        if (l.vectorMode) tag += " fcc_vector=\"1\"";
        if (!l.vstyles.empty()) tag += " fcc_vstyle=\"" + l.vstyles + "\"";
                if (!l.adjustStr.empty()) tag += " fcc_adjust=\"" + l.adjustStr + "\"";
                // (#2749) 图层身份 + 调色范围链接 + 层反相(线框/蒙版)
                tag += std::string(" fcc_layer_id=\"") + std::to_string(l.layerId) + "\"";
                if (l.inheritId > 0)   // (#3052) 继承目标(仅>0写)
                    tag += " fcc_inherit=\"" + std::to_string(l.inheritId) + "\"";
                if (!l.adjustMaskStr.empty()) tag += " fcc_adjust_mask=\"" + l.adjustMaskStr + "\"";
                if (l.inverted) tag += " fcc_mask_invert=\"1\"";
                char tbuf[96];
                snprintf(tbuf, sizeof(tbuf), " opacity=\"%.2f\" x=\"%d\" y=\"%d\"",
                         l.opacity, l.offX, l.offY);
                tag += tbuf;
                tag += compat::formatFccOffAttrs(l.fccOffX, l.fccOffY);   // (#3046) 帧层offset
                tag += "/>\n";
                stackXml += tag;
                done++;
                if (progress) progress((float)done / total * 0.7f, progressUser);
                continue;
            }
            // 不在序列中(尺寸不一致): 落到下方单独编码路径
        }

        // 线框层(curve/curve-text)数据 = RGBA(0,0,0,eraseMask);
        // (#2750) 蒙版层(mask)=完整RGBA像素(直通alpha=强度), 直接编码l.rgba
        std::vector<uint8_t> pixBuf;
        const uint8_t* pix = nullptr;
        bool isCurveData = (l.fccType == "curve" || l.fccType == "curve-text");
        if (isCurveData && l.vectorMode && l.rgba.size() >= (size_t)l.w * l.h * 4) {
            // (#2820/#13997) 矢量图线框层: 编码GPU渲染像素(显示内容), 供无GPU合成
            // 路径(缩略图/内嵌封面/合并导出)使用; 形状范围仍由fcc_curves表达
            pix = l.rgba.data();
        } else if (isCurveData) {
            pixBuf.resize((size_t)l.w * l.h * 4);
            for (size_t mi = 0; mi < (size_t)l.w * l.h; mi++) {
                pixBuf[mi * 4 + 0] = 0;
                pixBuf[mi * 4 + 1] = 0;
                pixBuf[mi * 4 + 2] = 0;
                uint8_t m = mi < l.eraseMask.size() ? l.eraseMask[mi] : 0;
                pixBuf[mi * 4 + 3] = m;
            }
            pix = pixBuf.data();
        } else {
            pix = l.rgba.data();
            if ((size_t)l.w * l.h * 4 > l.rgba.size()) {
                // (#2923) 空rgba惰性层: 文本层数据源在textboxes, 保留条目共享blank
                // (原continue会整层丢失=用户文本数据损失); 无数据源的空层丢弃(原语义)
                if (l.fccType != "text" || l.textboxes.empty()) continue;
                needBlank = true;
                blankRef = true;
                pix = nullptr;
            }
        }
        std::string layerFile;
        if (blankRef) {
            layerFile = "data/blank.png";
        } else {
        // AVIF优先(>64x64 有损q95, ≤64x64 无损), WebP交叉回退
        std::vector<uint8_t> encoded = encodeLayerRGBA(pix, l.w, l.h, webpQuality);
        if (encoded.empty()) {
            dbgPrint("[fcp] 警告: 图层%zu \"%s\" 编码失败(avif/webp), 已跳过!\n", i, l.name.c_str());
            continue; // 编码失败丢弃该层(不再静默)
        }
        // 扩展名按实际编码格式 (avif / webp)
        const char* ext = "webp";
        if (avifc::isAvifData(encoded.data(), encoded.size())) ext = "avif";
        layerFile = "data/layer" + std::to_string(i) + "." + ext;
        {
            FcpOutEntry e;
            e.name = layerFile;
            e.data = std::move(encoded);
            emit(std::move(e), layerSlotOf(l));   // (#3038) 图层条目按槽加密
        }
        }

        std::string fccType = l.fccType.empty() ? "normal" : l.fccType;
        stackXml += "    <layer src=\"" + layerFile + "\" name=\"" + l.name + "\"";
        stackXml += " fcc_type=\"" + fccType + "\"";
        if (!l.visible) stackXml += " visibility=\"hidden\"";
        stackXml += std::string(" fcc_locked=\"") + (l.locked ? "1" : "0") + "\"";
        // (#3038) 图层加密槽属性(非主槽才写; fullEnc档整档由security.bin判定)
        {
            int slotW = layerSlotOf(l);
            if (slotW > 0 && !(cryptoOn && sec->fullEnc)) stackXml += " fcc_enc=\"" + std::to_string(slotW) + "\"";
        }
        stackXml += std::string(" fcc_layer_id=\"") + std::to_string(l.layerId) + "\"";   // (#2749)
        if (l.inheritId > 0)   // (#3052) 继承目标(仅>0写, 旧档无属性零兼容)
            stackXml += " fcc_inherit=\"" + std::to_string(l.inheritId) + "\"";
        if (l.page >= 0) stackXml += " fcc_page=\"" + std::to_string(l.page) + "\"";       // (#2944) 页面归宿
        if (!l.curves.empty()) stackXml += " fcc_curves=\"" + l.curves + "\"";
        if (!l.textboxes.empty()) stackXml += " fcc_textboxes=\"" + l.textboxes + "\"";   // (#2947) 文本层
        if (!l.objIdx.empty()) stackXml += " fcc_objidx=\"" + l.objIdx + "\"";   // (#2952 D3/R4) 对象层锚点
        if (!l.objSegs.empty()) stackXml += " fcc_objsegs=\"" + l.objSegs + "\"";   // (#2968) 合并层段表
        // (#2820/#13997) 矢量图模式: 标记 + 每线框样式串
        if (l.vectorMode) stackXml += " fcc_vector=\"1\"";
        if (!l.vstyles.empty()) stackXml += " fcc_vstyle=\"" + l.vstyles + "\"";
        if (!l.adjustStr.empty()) stackXml += " fcc_adjust=\"" + l.adjustStr + "\"";
        if (!l.adjustMaskStr.empty()) stackXml += " fcc_adjust_mask=\"" + l.adjustMaskStr + "\"";  // (#2749)
        if (l.inverted) stackXml += " fcc_mask_invert=\"1\"";   // (#2749) 线框/蒙版层反相
        if (l.isAnimationFrame) {
            // 序列打包失败回退单独编码的动画帧: 保留帧属性
            char fbuf[160];
            snprintf(fbuf, sizeof(fbuf),
                     " fcc_anim_frame=\"1\" fcc_anim_idx=\"%d\" fcc_frame_dur=\"%d\" fcc_frame_interp=\"%d\"",
                     l.animFrameIdx, (int)(l.frameDurationSec * 1000.0 + 0.5), l.frameInterp);
            stackXml += fbuf;
            // (#3067 F5) SMIL参数集(口径同序列帧引用层)
            if (l.frameInterp == 3 || l.frameSpline[0] != 0.f || l.frameSpline[1] != 0.f ||
                l.frameSpline[2] != 1.f || l.frameSpline[3] != 1.f) {
                char sbuf[96];
                snprintf(sbuf, sizeof(sbuf),
                         " fcc_frame_spline=\"%.9g %.9g %.9g %.9g\"",
                         l.frameSpline[0], l.frameSpline[1],
                         l.frameSpline[2], l.frameSpline[3]);
                stackXml += sbuf;
            }
            if (l.frameRepeat != -1)
                stackXml += " fcc_frame_repeat=\"" + std::to_string(l.frameRepeat) + "\"";
            if (l.frameAdditive != 0)
                stackXml += " fcc_frame_additive=\"1\"";
        } else if (l.animFrameIdx >= 0) {
            // (#15159-3风主令) 动画标记关闭的帧组层: 帧归宿持久化(无fcc_anim_frame=
            // 播放/合成不渲染该层; 编辑器重载按idx恢复帧图层分组, 栈位置不变)
            stackXml += " fcc_anim_idx=\"" + std::to_string(l.animFrameIdx) + "\"";
        }
        char buf[128];
        snprintf(buf, sizeof(buf), " opacity=\"%.2f\" x=\"%d\" y=\"%d\"",
                 l.opacity, l.offX, l.offY);
        stackXml += buf;
        stackXml += compat::formatFccOffAttrs(l.fccOffX, l.fccOffY);   // (#3046) 图层offset偏移
        // (#2944图像层) 摆放缩放/旋转 + 自有标记(与插件侧 stack.xml 约定一致)
        if (l.image) {
            stackXml += " fcc_img=\"1\"";
            if (!l.imgHash.empty()) stackXml += " fcc_img_h=\"" + l.imgHash + "\"";
            if (!l.imgBbox.empty()) stackXml += " fcc_img_bbox=\"" + l.imgBbox + "\"";
            if (!l.imgMat.empty()) stackXml += " fcc_img_m=\"" + l.imgMat + "\"";
            if (l.imgEdited) stackXml += " fcc_img_edit=\"1\"";
        }
        if (l.image || l.scaleX != 1.f || l.scaleY != 1.f || l.rotation != 0.f) {
            // %.9g: float 十进制无损往返(#2944 — %.6f/%.4f 往返 1ULP 抖动会让
            // PDF 写回侧页签名量化翻边界, 未编辑页被误重写)
            snprintf(buf, sizeof(buf),
                     " fcc_scale_x=\"%.9g\" fcc_scale_y=\"%.9g\" fcc_rotation=\"%.9g\"",
                     l.scaleX, l.scaleY, l.rotation);
            stackXml += buf;
        }
        stackXml += "/>\n";


        done++;
        if (progress) progress((float)done / total * 0.7f, progressUser);
    }
    stackXml += "  </stack>\n</image>\n";
    // (#2923) 惰性文本层共享的blank条目(全0画布PNG, 一次编码多处引用)
    // (#3038) 文档级内容条目槽: 全加密→主槽0, 否则明文(-1)
    const int docSlot = (cryptoOn && sec->fullEnc) ? 0 : -1;
    if (needBlank) {
        std::vector<uint8_t> zero((size_t)canvasW * canvasH * 4, 0);
        std::vector<uint8_t> blankPng = encodeLayerRGBA(zero.data(), canvasW, canvasH, webpQuality);
        if (!blankPng.empty()) {
            FcpOutEntry e;
            e.name = "data/blank.png";
            e.data = std::move(blankPng);
            emit(std::move(e), docSlot);
        }
    }
    {
        FcpOutEntry e;
        e.name = "stack.xml";
        e.data.assign(stackXml.begin(), stackXml.end());
        emit(std::move(e), docSlot);   // (#3038) 全加密: stack.xml密文(渐进读需密码)
    }
    done++;

    // 3. 容器元数据条目 ".fcc.json"(sidecar 内容; P7 恒含 format_version=
    // 当前 FCP 容器版本，其余键含 meta_version/未知键原样保留)
    if (!metaJson.empty()) {
        std::string stamped;
        compat::stampFcpMetadataFormatVersion(metaJson, stamped); // 失败原样透传
        FcpOutEntry e;
        e.name = kFcpMetaEntry;
        e.data.assign(stamped.begin(), stamped.end());
        emit(std::move(e), docSlot);   // (#3038)
    }

    // 3.1 (#3036) 撤销/重做历史条目 ".fcc.history.json"({ts,undo,redo}紧凑格式)
    if (!historyJson.empty()) {
        FcpOutEntry e;
        e.name = kFcpHistoryEntry;
        e.data.assign(historyJson.begin(), historyJson.end());
        emit(std::move(e), docSlot);   // (#3038)
    }

    // 3.5 用户元数据条目 (metadata/manifest.json + metadata/data/<id>)
    // 不限个数不限长度, 支持文本/二进制/音频; 全部STORED不压缩
    // 动画帧图层的frameMetadata合入(帧级条目: frame字段=animFrameIdx)
    {
        std::vector<FcpMetadataItem> allItems = metaItems;   // 文件级条目(frame=-1)
        // (#2974) 帧级条目组首层去重: 同帧多层只合入首个遇到的层(帧级元数据组
        // 内同值冗余, 多层合入=播放器重复触发); 旧格式组恰1层=原行为
        std::set<int> frameMetaDone;
        for (const auto& l : layers) {
            if (!l.isAnimationFrame) continue;
            if (!frameMetaDone.insert(l.animFrameIdx).second) continue;   // 组首层已合入
            for (const auto& fm : l.frameMetadata) {
                if (fm.data.empty() && fm.type != "text") continue;
                FcpMetadataItem copy = fm;
                copy.frame = l.animFrameIdx;                 // 帧号(帧组归属, fcc_anim_idx)
                copy.frameLayer = l.layerId;                 // A3: 帧图层histId(插帧/重排不漂移)
                allItems.push_back(std::move(copy));
            }
        }
        // A1(#2859): id规范化 — 已有id(旧档解析补号/编辑保留)原样; 新增条目
        // (id=-1)取max+1递增 → data文件名跨增删/重排稳定, ZIP重打包未动条目字节不变
        if (!allItems.empty()) {
            int maxId = -1;
            for (const auto& it : allItems)
                if (it.id > maxId) maxId = it.id;
            for (auto& it : allItems)
                if (it.id < 0) it.id = ++maxId;
            std::string manifestJson;
            FcpMetadataItem::serializeManifest(allItems, manifestJson);
            {
                FcpOutEntry e;
                e.name = "metadata/manifest.json";   // 清单: name/type/file/size[/frame][/id/frame_layer]
                e.data.assign(manifestJson.begin(), manifestJson.end());
                emit(std::move(e), docSlot);   // (#3038)
            }
            for (size_t mi = 0; mi < allItems.size(); mi++) {
                FcpOutEntry e;
                // 与manifest的file字段(data/<id>)对应 — 序号仅作迭代变量
                e.name = "metadata/data/" + std::to_string(allItems[mi].id);
                e.data = allItems[mi].data;                      // 深拷贝原始字节(不限长度, STORED不压缩)
                emit(std::move(e), docSlot);                     // (#3038)
            }
        }
    }


    // 4. 缩略图：合成所有层 → 256px WebP(无损, 独立于图层编码策略)
    {
        FcpDocument tmp;
        tmp.loaded = true;
        tmp.canvasW = canvasW;
        tmp.canvasH = canvasH;
        tmp.layers = layers;
        // (#15378风主令) 图层加密: 容器内缩略图条目在非fullEnc档为明文 → 不得
        // 包含加密图层像素(解锁与否, 会话已解锁时编辑器持有解密像素尤其要剔除);
        // fullEnc档条目随主槽加密(解锁后秒开=主画面口径)不过滤
        if (!(cryptoOn && sec->fullEnc)) {
            tmp.layers.erase(std::remove_if(
                                 tmp.layers.begin(), tmp.layers.end(),
                                 [](const FcpLayerInfo& l) {
                                     return l.encSlot > 0 || l.encLocked;
                                 }),
                             tmp.layers.end());
        }
        std::vector<uint8_t> merged;
        // (#2790) 内嵌缩略图=最终画面: 图层调色/滤镜/美颜按 CPU 效果链起效,
        // 与看图侧 GPU 合成一致(旧版只铺原始像素 → 缩略图缺效果)
        if (compositeFcp(tmp, merged, true)) {
            int tw = canvasW, th = canvasH;
            if (tw > 256 || th > 256) {
                float s = 256.f / std::max(tw, th);
                tw = (int)(tw * s);
                th = (int)(th * s);
            }
            std::vector<uint8_t> thumb((size_t)tw * th * 4, 0);
            for (int y = 0; y < th; y++) {
                int sy = y * canvasH / th;
                for (int x = 0; x < tw; x++) {
                    int sx = x * canvasW / tw;
                    memcpy(thumb.data() + (size_t)(y * tw + x) * 4,
                           merged.data() + (size_t)(sy * canvasW + sx) * 4, 4);
                }
            }
            // 缩略图 WebP 无损优先(快), AVIF回退
            auto thumbWebp = encodeWebpLosslessRGBA(thumb.data(), tw, th);
            if (!thumbWebp.empty()) {
                FcpOutEntry e;
                e.name = "Thumbnails/thumbnail.webp";
                e.data = std::move(thumbWebp);
                emit(std::move(e), docSlot);   // (#3038) 全加密: 缩略图不泄露画面
            } else {
                auto thumbAvif = avifc::encodeRGBA(thumb.data(), tw, th, 100, true, 8);
                if (!thumbAvif.empty()) {
                    FcpOutEntry e;
                    e.name = "Thumbnails/thumbnail.avif";
                    e.data = std::move(thumbAvif);
                    emit(std::move(e), docSlot);   // (#3038)
                }
            }
        }
        tmp.layers.clear();
    }
    if (progress) progress(0.8f, progressUser);
    // (#3038) 槽密钥缺失等加密失败 → 整体失败(调用方拒绝落盘, 防明文误存)
    if (encFailed) {
        dbgPrint("[fcp] 保存失败: 加密条目密钥缺失/加密失败 %s\n", keyPath.c_str());
        return false;
    }
    return true;
}

// ============================================================================
// 单文件保存（STORED ZIP 写入，与 editor.cpp writeZipFile 同构）
// ============================================================================
static void writeU16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(v & 0xFF);
    out.push_back((v >> 8) & 0xFF);
}
static void writeU32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(v & 0xFF);
    out.push_back((v >> 8) & 0xFF);
    out.push_back((v >> 16) & 0xFF);
    out.push_back((v >> 24) & 0xFF);
}

struct FcpSaveCtx {
    std::vector<std::vector<uint8_t>> blobs; // name\0data 形式不适用于流式，这里直接缓存
    // 简单做法: 收集所有条目再写（与 editor.cpp writeZipFile 相同）
    std::vector<FcpOutEntry> entries;
};

static void fcpCollectEntry(FcpOutEntry entry, void* userData) {
    auto* ctx = (FcpSaveCtx*)userData;
    ctx->entries.push_back(std::move(entry));
}

static bool fcpWriteZipFile(const std::string& path, const std::vector<FcpOutEntry>& entries) {
    FILE* f = nullptr;
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring wpath(wlen > 0 ? wlen - 1 : 0, 0);
    if (wlen > 1) MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    f = _wfopen(wpath.c_str(), L"wb");
#else
    f = fopen(path.c_str(), "wb");
#endif
    if (!f) return false;

    struct Cd {
        std::string name;
        uint32_t crc, size, offset;
    };
    std::vector<Cd> centralDir;
    uint32_t offset = 0;

    for (const auto& e : entries) {
        std::vector<uint8_t> hdr;
        writeU32(hdr, 0x04034b50);
        writeU16(hdr, 20);
        writeU16(hdr, 0);
        writeU16(hdr, 0); // STORED
        writeU16(hdr, 0);
        writeU16(hdr, 0);
        writeU32(hdr, e.crc32_val);
        writeU32(hdr, (uint32_t)e.data.size());
        writeU32(hdr, (uint32_t)e.data.size());
        writeU16(hdr, (uint16_t)e.name.size());
        writeU16(hdr, 0);
        fwrite(hdr.data(), 1, hdr.size(), f);
        fwrite(e.name.data(), 1, e.name.size(), f);
        fwrite(e.data.data(), 1, e.data.size(), f);
        centralDir.push_back({e.name, e.crc32_val, (uint32_t)e.data.size(), offset});
        offset += (uint32_t)(hdr.size() + e.name.size() + e.data.size());
    }

    uint32_t cdStart = offset;
    uint32_t cdEnd = cdStart;
    for (const auto& c : centralDir) {
        std::vector<uint8_t> cd;
        writeU32(cd, 0x02014b50);
        writeU16(cd, 20);
        writeU16(cd, 20);
        writeU16(cd, 0);
        writeU16(cd, 0);
        writeU16(cd, 0);
        writeU16(cd, 0);
        writeU32(cd, c.crc);
        writeU32(cd, c.size);
        writeU32(cd, c.size);
        writeU16(cd, (uint16_t)c.name.size());
        writeU16(cd, 0);
        writeU16(cd, 0);
        writeU16(cd, 0);
        writeU16(cd, 0);
        writeU32(cd, 0);
        writeU32(cd, c.offset);
        fwrite(cd.data(), 1, cd.size(), f);
        fwrite(c.name.data(), 1, c.name.size(), f);
        cdEnd += 46 + c.name.size();
    }

    std::vector<uint8_t> eocd;
    writeU32(eocd, 0x06054b50);
    writeU16(eocd, 0);
    writeU16(eocd, 0);
    writeU16(eocd, (uint16_t)centralDir.size());
    writeU16(eocd, (uint16_t)centralDir.size());
    writeU32(eocd, cdEnd - cdStart);
    writeU32(eocd, cdStart);
    writeU16(eocd, 0);
    fwrite(eocd.data(), 1, eocd.size(), f);
    fclose(f);
    return true;
}

bool saveFcpFile(const std::string& path, int canvasW, int canvasH,
                   const std::vector<FcpLayerInfo>& layers, const std::string& metaJson,
                   float webpQuality, const FcpAnimSettings* anim,
                   const std::vector<FcpMetadataItem>& metaItems, float frameQuality,
                   const FcpCanvasOrient* orient, const std::string& historyJson) {
    // (#3058) 路径写互斥: 整文件重写与后台元数据落盘串行
    std::shared_ptr<std::mutex> wm = fcpWriteMutexFor(path);
    std::lock_guard<std::mutex> wl(*wm);
    FcpSaveCtx ctx;
    if (!buildFcpEntries(canvasW, canvasH, layers, metaJson,
                          fcpCollectEntry, &ctx, webpQuality, nullptr, nullptr, anim,
                          metaItems, frameQuality, orient, historyJson))
        return false;
    return fcpWriteZipFile(path, ctx.entries);
}

// ============================================================================
// 轻量读FCP容器元数据条目(".fcc.json") — 只读ZIP条目, 不解码任何图层像素
// (loadFcp全文档解码28层AVIF需秒级, 轻量场景不能承受)
// ============================================================================
std::string loadFcpMetadata(const std::string& path) {
    // (#3058) 内存overlay优先: 待落盘的最新元数据即时可见(""=删除已排队)
    {
        std::lock_guard<std::mutex> lk(s_metaOvMtx);
        auto it = s_metaOverlay.find(path);
        if (it != s_metaOverlay.end() && it->second.hasMeta)
            return it->second.meta;
    }
    // (#3058) 映射零拷贝读: 旧实现整文件读入RAM(数百MB的.fcc每次元数据读取
    // 全量IO, 打开首帧/调色恢复/旋转基线等场景明显拖速)
    MappedFile mapped;
    std::vector<uint8_t> fileBytes;
    const uint8_t* data = nullptr;
    size_t size = 0;
    if (mapped.open(path) && mapped.ok() && mapped.size() > 0) {
        data = mapped.data(); size = mapped.size();
    } else {
        if (!readFileBytesImpl(path, fileBytes) || fileBytes.empty()) return "";
        data = fileBytes.data(); size = fileBytes.size();
    }
    auto entries = zipReadEntries(data, size);
    int mtIdx = zipFindFile(entries, "mimetype");
    if (mtIdx < 0) return "";
    auto mtb = zipExtractFile(data, size, entries[mtIdx]);
    std::string mt(mtb.begin(), mtb.end());
    if (mt != kMimetype) return "";
    int miIdx = zipFindFile(entries, kFcpMetaEntry);
    if (miIdx < 0) return "";
    // (#3038) FCE加密元数据条目经会话解密(无密钥→空, 调用方按无元数据处理)
    std::vector<uint8_t> mb;
    if (!extractPlainEntry(data, size, entries, miIdx, path, mb)) return "";
    return std::string(mb.begin(), mb.end());
}

// (#2957) 轻量读画布旋转/翻转标记(纯stack.xml文本, 零像素解码)
bool loadFcpCanvasOrient(const std::string& path, FcpCanvasOrient& out) {
    out = FcpCanvasOrient{};
    std::vector<uint8_t> bytes;
    if (!readFileBytesImpl(path, bytes) || bytes.empty()) return false;
    auto entries = zipReadEntries(bytes.data(), bytes.size());
    int mtIdx = zipFindFile(entries, "mimetype");
    if (mtIdx < 0) return false;
    auto mtb = zipExtractFile(bytes.data(), bytes.size(), entries[mtIdx]);
    std::string mt(mtb.begin(), mtb.end());
    if (mt != kMimetype) return false;
    int sIdx = zipFindFile(entries, "stack.xml");
    if (sIdx < 0) return false;
    std::vector<uint8_t> xb;   // (#3038) stack.xml可能FCE加密(全加密档无密钥→false)
    if (!extractPlainEntry(bytes.data(), bytes.size(), entries, sIdx, path, xb)) return false;
    std::string stackXml(xb.begin(), xb.end());
    auto imgPos = stackXml.find("<image");
    if (imgPos == std::string::npos) return false;
    auto imgEnd = stackXml.find('>', imgPos);
    std::string imgTag = (imgEnd != std::string::npos)
        ? stackXml.substr(imgPos, imgEnd - imgPos + 1) : std::string();
    if (imgTag.empty()) return false;
    out.rot = std::atoi(extractAttr(imgTag, "fcc_canvas_rot").c_str());
    out.rot = ((out.rot % 360) + 360) % 360;
    out.flipH = hasAttr(imgTag, "fcc_canvas_flip_h");
    out.flipV = hasAttr(imgTag, "fcc_canvas_flip_v");
    return true;
}

// ============================================================================
// (#3002风主令) 多页 .fcc 看图导航 — 轻量页结构查询(fcc_page 图层归属)
// 整档读对数百MB PDF派生工程=数十ms~秒级, 而目录扫描逐文件都要问页数(主线程
// applyPaths) → 只定点读尾部中央目录 + stack.xml, 零全档读取/零像素解码。
// ============================================================================
static FILE* openFileRbImpl(const std::string& path) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return nullptr;
    std::wstring wpath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    return _wfopen(wpath.c_str(), L"rb");
#else
    return fopen(path.c_str(), "rb");
#endif
}

static bool seekReadImpl(FILE* f, uint64_t off, size_t len, std::vector<uint8_t>& buf) {
#ifdef _WIN32
    if (_fseeki64(f, (__int64)off, SEEK_SET) != 0) return false;
#else
    if (fseeko(f, (off_t)off, SEEK_SET) != 0) return false;
#endif
    buf.resize(len);
    return len == 0 || fread(buf.data(), 1, len, f) == len;
}

// ZIP 定点读单个条目: 中央目录项给的是文件内绝对偏移 → 读局部头+数据段后交
// zipExtractFile(STORED直取/DEFLATE stb zlib)。localHeaderOffset 改写为0使其
// 在局部缓冲上工作。
static bool readZipEntryAt(FILE* f, const ZipFileEntry& e, std::vector<uint8_t>& out) {
    std::vector<uint8_t> hdr;
    if (!seekReadImpl(f, e.localHeaderOffset, 30, hdr) || hdr.size() < 30) return false;
    if (hdr[0] != 0x50 || hdr[1] != 0x4b || hdr[2] != 0x03 || hdr[3] != 0x04) return false;
    auto rd16h = [&](size_t p) -> uint16_t { return (uint16_t)(hdr[p] | (hdr[p + 1] << 8)); };
    size_t total = 30 + rd16h(26) + rd16h(28) + e.compressedSize;
    std::vector<uint8_t> chunk;
    if (!seekReadImpl(f, e.localHeaderOffset, total, chunk)) return false;
    ZipFileEntry local = e;
    local.localHeaderOffset = 0;
    out = zipExtractFile(chunk.data(), chunk.size(), local);
    return !out.empty();
}

// (#3045) 文件级ZIP中央目录读取 — viewerPageList 原尾窗逻辑提炼:
// 尾部窗口(128KB)找EOCD → CD条目解析; EOCD起点在窗外时按真实范围重读一次
// (中央目录>8MB的超大ZIP拒绝)。零全档读入, 供缩略图定点读/页查询复用。
static bool readZipCdEntriesFile(FILE* raw, long long sz, std::vector<ZipFileEntry>& entries) {
    auto rd16 = [](const uint8_t* p) -> uint16_t { return (uint16_t)(p[0] | (p[1] << 8)); };
    auto rd32 = [](const uint8_t* p) -> uint32_t {
        return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24));
    };
    uint64_t base = ((uint64_t)sz > 128 * 1024ull) ? (uint64_t)sz - 128 * 1024ull : 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        std::vector<uint8_t> buf;
        if (!seekReadImpl(raw, base, (size_t)((uint64_t)sz - base), buf)) return false;
        size_t eocd = (size_t)-1;
        for (size_t i = buf.size() - 22 + 1; i-- > 0;) {
            if (buf[i] == 0x50 && buf[i + 1] == 0x4b && buf[i + 2] == 0x05 &&
                buf[i + 3] == 0x06) { eocd = i; break; }
        }
        if (eocd == (size_t)-1) return false;
        uint32_t cdOff = rd32(buf.data() + eocd + 16);
        if (cdOff < base) {
            if ((uint64_t)sz - cdOff > 8u * 1024 * 1024) return false;  // 超大ZIP不展开
            base = cdOff;
            continue;
        }
        uint16_t num = rd16(buf.data() + eocd + 10);
        size_t pos = (size_t)(cdOff - base);
        for (uint16_t i = 0; i < num && pos + 46 <= buf.size(); i++) {
            if (buf[pos] != 0x50 || buf[pos + 1] != 0x4b || buf[pos + 2] != 0x01 ||
                buf[pos + 3] != 0x02) break;
            ZipFileEntry e;
            e.compressionMethod = rd16(buf.data() + pos + 10);
            e.crc32_val = rd32(buf.data() + pos + 16);
            e.compressedSize = rd32(buf.data() + pos + 20);
            e.uncompressedSize = rd32(buf.data() + pos + 24);
            uint16_t nameLen = rd16(buf.data() + pos + 28);
            uint16_t extraLen = rd16(buf.data() + pos + 30);
            uint16_t commentLen = rd16(buf.data() + pos + 32);
            e.localHeaderOffset = rd32(buf.data() + pos + 42);
            if (pos + 46 + nameLen <= buf.size())
                e.name.assign((const char*)(buf.data() + pos + 46), nameLen);
            entries.push_back(std::move(e));
            pos += 46 + nameLen + extraLen + commentLen;
        }
        break;
    }
    return !entries.empty();
}

// (#3045①大图秒开) 渐进首屏: 容器缩略图条目文件级定点直读 — 详见
// fcp_format.h 声明处注释。失败一律 false, 调用方回退全量解码路径。
bool loadFcpThumbnailQuick(const std::string& path,
                           std::vector<uint8_t>& outRGBA,
                           int& outW, int& outH,
                           int& outCanvasW, int& outCanvasH,
                           int pageFilter, const std::string& keyPath) {
    outRGBA.clear();
    outW = outH = outCanvasW = outCanvasH = 0;
    FILE* raw = openFileRbImpl(path);
    if (!raw) return false;
    std::unique_ptr<FILE, decltype(&fclose)> guard(raw, fclose);
#ifdef _WIN32
    if (_fseeki64(raw, 0, SEEK_END) != 0) return false;
    long long sz = _ftelli64(raw);
#else
    if (fseeko(raw, 0, SEEK_END) != 0) return false;
    off_t sz = ftello(raw);
#endif
    if (sz < 22) return false;
    std::vector<ZipFileEntry> entries;
    if (!readZipCdEntriesFile(raw, sz, entries)) return false;

    // 只认 FCP 容器
    int mtIdx = zipFindFile(entries, "mimetype");
    if (mtIdx < 0) return false;
    std::vector<uint8_t> mtb;
    if (!readZipEntryAt(raw, entries[mtIdx], mtb)) return false;
    if (std::string(mtb.begin(), mtb.end()) != kMimetype) return false;

    // stack.xml: 画布尺寸 + 页组结构(⑤FCE条目经plainEntryBytes, 无密钥→回退全量)
    int sIdx = zipFindFile(entries, "stack.xml");
    if (sIdx < 0) return false;
    std::vector<uint8_t> xb;
    if (!readZipEntryAt(raw, entries[sIdx], xb)) return false;
    std::vector<uint8_t> xPlain;
    if (!crypto::plainEntryBytes(keyPath, xb.data(), xb.size(), xPlain)) return false;
    std::string stackXml(xPlain.begin(), xPlain.end());
    auto imgPos = stackXml.find("<image");
    if (imgPos == std::string::npos) return false;
    auto imgEnd = stackXml.find('>', imgPos);
    if (imgEnd == std::string::npos) return false;
    std::string imgTag = stackXml.substr(imgPos, imgEnd - imgPos);
    outCanvasW = std::atoi(extractAttr(imgTag, "w").c_str());
    outCanvasH = std::atoi(extractAttr(imgTag, "h").c_str());
    if (outCanvasW <= 0 || outCanvasH <= 0) return false;

    // 缩略图画面=stack序首个页组(fcpStaticCurGroups口径); 请求页≠该页→回退
    // 全量(pageFilter链路按页解码), 避免错误页面闪现
    int firstPage = -1;
    bool anyPage = false;
    size_t searchPos = 0;
    while (true) {
        auto layerPos = stackXml.find("<layer", searchPos);
        if (layerPos == std::string::npos) break;
        auto layerEnd = stackXml.find("/>", layerPos);
        if (layerEnd == std::string::npos) break;
        std::string tag = stackXml.substr(layerPos, layerEnd - layerPos + 2);
        searchPos = layerEnd + 2;
        auto pg = extractAttr(tag, "fcc_page");
        if (pg.empty()) continue;
        int p = std::atoi(pg.c_str());
        if (p >= 0) { anyPage = true; if (firstPage < 0) firstPage = p; }
    }
    if (pageFilter >= 0 && (!anyPage || pageFilter != firstPage)) return false;

    // 缩略图条目: webp(优先) → avif(回退) → png(旧ora兼容), 单次命中
    const char* thumbNames[3] = {
        "Thumbnails/thumbnail.webp", "Thumbnails/thumbnail.avif",
        "Thumbnails/thumbnail.png"};
    int tIdx = -1;
    for (const char* n : thumbNames) {
        tIdx = zipFindFile(entries, n);
        if (tIdx >= 0) break;
    }
    if (tIdx < 0) return false;
    std::vector<uint8_t> tb;
    if (!readZipEntryAt(raw, entries[tIdx], tb)) return false;
    std::vector<uint8_t> tPlain;
    if (!crypto::plainEntryBytes(keyPath, tb.data(), tb.size(), tPlain)) return false;
    if (!decodeLayerRGBA(tPlain.data(), tPlain.size(), outW, outH, outRGBA)) return false;
    return outW > 0 && outH > 0 && !outRGBA.empty();
}

// (#3002风主令) 多页 .fcc 看图导航 — 轻量页结构查询(与插件多页格式同机制)
bool viewerPageList(const std::string& path, std::vector<int>& outPages) {
    outPages.clear();
    FILE* raw = openFileRbImpl(path);
    if (!raw) return false;
    std::unique_ptr<FILE, decltype(&fclose)> guard(raw, fclose);

#ifdef _WIN32
    if (_fseeki64(raw, 0, SEEK_END) != 0) return false;
    long long sz = _ftelli64(raw);
#else
    if (fseeko(raw, 0, SEEK_END) != 0) return false;
    off_t sz = ftello(raw);
#endif
    if (sz < 22) return false;
    std::vector<ZipFileEntry> entries;
    if (!readZipCdEntriesFile(raw, sz, entries)) return false;

    // 只认 FCP 容器(ora 无页结构)
    int mtIdx = zipFindFile(entries, "mimetype");
    if (mtIdx < 0) return false;
    std::vector<uint8_t> mtb;
    if (!readZipEntryAt(raw, entries[mtIdx], mtb)) return false;
    if (std::string(mtb.begin(), mtb.end()) != kMimetype) return false;

    int sIdx = zipFindFile(entries, "stack.xml");
    if (sIdx < 0) return false;
    std::vector<uint8_t> xb;
    if (!readZipEntryAt(raw, entries[sIdx], xb)) return false;
    // (#3038) 全加密档: stack.xml为FCE负载, 会话无主密钥→按无页结构降级
    std::vector<uint8_t> xPlain;
    if (!fcp::crypto::plainEntryBytes(path, xb.data(), xb.size(), xPlain)) return false;
    std::string stackXml(xPlain.begin(), xPlain.end());

    // 动画文档不展开逐页: 帧≠页, 播放由 FcpAnimPlayer 接管(判据同 isAnimatedFile)
    auto imgPos = stackXml.find("<image");
    if (imgPos == std::string::npos) return false;
    std::string imgHead = stackXml.substr(imgPos, std::min<size_t>(256, stackXml.size() - imgPos));
    if (imgHead.find("fcc_anim=\"1\"") != std::string::npos) return false;

    size_t searchPos = 0;
    while (true) {
        auto layerPos = stackXml.find("<layer", searchPos);
        if (layerPos == std::string::npos) break;
        auto layerEnd = stackXml.find("/>", layerPos);
        if (layerEnd == std::string::npos) break;
        std::string tag = stackXml.substr(layerPos, layerEnd - layerPos + 2);
        searchPos = layerEnd + 2;
        auto pg = extractAttr(tag, "fcc_page");
        if (pg.empty()) continue;
        int p = std::atoi(pg.c_str());
        if (p >= 0) outPages.push_back(p);
    }
    std::sort(outPages.begin(), outPages.end());
    outPages.erase(std::unique(outPages.begin(), outPages.end()), outPages.end());
    return !outPages.empty();
}

// ============================================================================
// (#3058) .fcc容器元数据「内存overlay + 后台异步落盘」基础设施
// 看图交互(R键旋转/调色面板防抖等)高频小改旧实现=主线程整包重写
// (path+".tmpmeta"→rename): 大.fcc秒级卡顿+临时文件可见, 且播放器长期
// 只读映射使rename必然失败(元数据静默丢失)。新架构:
//   写 = 内存overlay立即返回; loadFcpMetadata/loadFcpHistory overlay优先
//        → 进程内所有读路径即时看到最新值
//   后台worker去抖落盘, 两种方式均零临时文件、不动其余条目字节:
//   A. 原位槽位更新: 目标条目STORED且新负载(尾随空格填充至同长)恰装下槽位
//      → 覆写条目数据+CRC(本地头/中央目录), µs级, 文件长度不变。
//      JSON尾随空格=合法空白(RFC8259), nlohmann/文本扫描器/壳扩展均兼容;
//      fullEnc档明文先填充再加密(FCE1负载长=明文长+34, 恰补齐槽位)。
//   B. 尾部追加更新: 增长/插入/删除/原槽DEFLATE → 文件尾追加新本地条目
//      (8K对齐预留容量, 后续走原位) + 重建中央目录(保留记录字节级透传,
//      剔除被替换/删除/drop条目) + 追加新EOCD。旧EOCD在落位前始终有效
//      → 崩溃安全; 无需rename → 与进行中的只读映射共存。
//   失败(被占用/只读属性等)按退避重试, 数据滞留内存不丢; flushFcpMetaWrites
//   同步兜底(显式烘焙/退出)。写互斥见fcpWriteMutexFor。
// ============================================================================

// 注册表状态见文件头(#3058声明置前); 此处为取锁实现。
std::shared_ptr<std::mutex> fcpWriteMutexFor(const std::string& path) {
    std::lock_guard<std::mutex> lk(s_fcpWmRegMtx);
    auto& p = s_fcpWriteMtxs[path];
    if (!p) p = std::make_shared<std::mutex>();
    return p;
}

// ---- 原位写入句柄/pwrite ----
#ifdef _WIN32
using FcpFileHandle = HANDLE;
static const FcpFileHandle kFcpFileInvalid = INVALID_HANDLE_VALUE;   // (INVALID_HANDLE_VALUE非常量表达式)
static FcpFileHandle fcpOpenWriteHandle(const std::string& path) {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return kFcpFileInvalid;
    std::wstring wpath(wlen - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    // FILE_SHARE_READ: 与进行中的只读映射/读取器共存(MappedFile侧需允许SHARE_WRITE)
    return CreateFileW(wpath.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}
static bool fcpPwriteAt(FcpFileHandle h, uint64_t off, const void* p, size_t n) {
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)off;
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    DWORD done = 0;
    if (!WriteFile(h, p, (DWORD)n, &done, nullptr) || done != n) return false;
    return true;
}
static void fcpFlushHandle(FcpFileHandle h) { FlushFileBuffers(h); }
static void fcpCloseHandle(FcpFileHandle h) { CloseHandle(h); }
#else
#include <unistd.h>
using FcpFileHandle = int;
constexpr FcpFileHandle kFcpFileInvalid = -1;
static FcpFileHandle fcpOpenWriteHandle(const std::string& path) {
    return ::open(path.c_str(), O_WRONLY);
}
static bool fcpPwriteAt(FcpFileHandle h, uint64_t off, const void* p, size_t n) {
    ssize_t done = ::pwrite(h, p, n, (off_t)off);
    return done == (ssize_t)n;
}
static void fcpFlushHandle(FcpFileHandle h) { fsync(h); }
static void fcpCloseHandle(FcpFileHandle h) { ::close(h); }
#endif

// ---- 中央目录解析(带每条记录字节区间, 供追加式更新原样透传) ----
struct FcpCdRecord {
    ZipFileEntry e;
    uint64_t cdPos = 0;   // 记录头(46字节)起始
    uint64_t recEnd = 0;  // 记录结束(含name/extra/comment)
};
static bool fcpParseCentralDir(const uint8_t* data, size_t size,
                               std::vector<FcpCdRecord>& out, uint64_t& outEocd) {
    out.clear();
    outEocd = 0;
    if (size < 22) return false;
    auto rd16 = [](const uint8_t* p) -> uint16_t {
        return (uint16_t)(p[0] | (p[1] << 8)); };
    auto rd32 = [](const uint8_t* p) -> uint32_t {
        return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)); };
    size_t scanStart = (size >= 65558) ? size - 65558 : 0;
    size_t eocd = (size_t)-1;
    for (size_t i = size - 22 + 1; i-- > scanStart; ) {
        if (data[i]==0x50 && data[i+1]==0x4b && data[i+2]==0x05 && data[i+3]==0x06) {
            eocd = i; break; }
    }
    if (eocd == (size_t)-1) return false;
    uint16_t numEntries = rd16(data + eocd + 10);
    uint32_t cdOffset = rd32(data + eocd + 16);
    if (cdOffset >= size) return false;
    uint64_t pos = cdOffset;
    for (uint16_t i = 0; i < numEntries && pos + 46 <= size; i++) {
        if (data[pos]!=0x50 || data[pos+1]!=0x4b || data[pos+2]!=0x01 || data[pos+3]!=0x02) break;
        FcpCdRecord r;
        r.cdPos = pos;
        r.e.compressionMethod = rd16(data + pos + 10);
        r.e.crc32_val = rd32(data + pos + 16);
        r.e.compressedSize = rd32(data + pos + 20);
        r.e.uncompressedSize = rd32(data + pos + 24);
        uint16_t nameLen = rd16(data + pos + 28);
        uint16_t extraLen = rd16(data + pos + 30);
        uint16_t commentLen = rd16(data + pos + 32);
        r.e.localHeaderOffset = rd32(data + pos + 42);
        if (pos + 46 + nameLen > size) break;
        r.e.name.assign((const char*)(data + pos + 46), nameLen);
        r.recEnd = pos + 46 + nameLen + extraLen + commentLen;
        if (r.recEnd > size) break;
        out.push_back(std::move(r));
        pos = r.recEnd;
    }
    if (out.empty()) return false;
    outEocd = eocd;
    return true;
}

// FCE1加密负载固定开销: magic4+ver1+slot1+nonce12+tag16 (密文与明文等长)
static constexpr size_t kFceOverhead = 34;

// 元数据条目负载构造: 明文=空格填充至finalCap; fullEnc=明文填充至finalCap-34
// 后加密(负载恰finalCap)。text须≤对应明文容量(调用方判定)。
static std::vector<uint8_t> fcpBuildPaddedPayload(const std::string& text, size_t finalCap,
                                                  bool encNow,
                                                  const uint8_t masterKey[fcp::crypto::kKeyLen]) {
    if (!encNow) {
        std::vector<uint8_t> v(text.begin(), text.end());
        v.resize(finalCap, ' ');
        return v;
    }
    if (finalCap < kFceOverhead) return {};
    std::string padded = text;
    padded.resize(finalCap - kFceOverhead, ' ');
    auto enc = fcp::crypto::encryptEntryPayload(masterKey, 0,
                                                (const uint8_t*)padded.data(), padded.size());
    if (enc.size() != finalCap) return {};   // 理论不发生(长度确定性)
    return enc;
}

// (#3036) 容器条目替换通用实现 — 零像素解码, 其余条目原样保留(STORED重写全部)
// setEntries: 名→新文本(替换/插入); removeNames: 待删除条目名
// P7 红线: 文件格式版本高于本版(stack.xml fcc_version > kFcpFormatVersion)
// → 拒绝写入(只读保护 — 防止降级写丢未来版本数据), 返回 false。
static bool writeFcpZipEntries(
    const std::string& path,
    const std::vector<std::pair<std::string, std::string>>& setEntries,
    const std::vector<std::string>& removeNames) {
    // (#3058) 路径写互斥: 与后台元数据落盘/编辑器整文件重写串行(防交错撕裂)
    std::shared_ptr<std::mutex> wm = fcpWriteMutexFor(path);
    std::lock_guard<std::mutex> wl(*wm);
    // 读原文件全部条目(mmap大文件零拷贝)
    MappedFile mapped;
    std::vector<uint8_t> fileBytes;
    const uint8_t* data = nullptr;
    size_t size = 0;
    if (mapped.open(path) && mapped.ok() && mapped.size() > 0) {
        data = mapped.data(); size = mapped.size();
    } else {
        if (!readFileBytesImpl(path, fileBytes) || fileBytes.empty()) return false;
        data = fileBytes.data(); size = fileBytes.size();
    }
    auto entries = zipReadEntries(data, size);
    int mtIdx = zipFindFile(entries, "mimetype");
    if (mtIdx < 0) return false;
    auto mtb = zipExtractFile(data, size, entries[mtIdx]);
    std::string mt(mtb.begin(), mtb.end());
    if (mt != kMimetype) return false;
    // P7: 只读保护 — 未知更高版本文件禁止任何写路径（本函数族是看图模式
    // 元数据/历史烘焙的唯一写入口；版本判定纯函数由 tests/compat 覆盖）
    // (#3038) 加密档策略: stack.xml为FCE时须会话主密钥解密做版本判定, 无密钥
    // →拒绝写入(不可盲改加密容器); fullEnc时新写入条目负载以slot0加密。
    fcp::crypto::DocSecurity sec;
    bool secActive = fcp::crypto::loadDocSecurity(path, &sec);
    if (secActive && sec.readOnly) {   // (#3038) 只读模式(#15380): 看图侧元数据/历史写入同样禁止
        dbgPrint("[fcp] 拒绝写入: %s 处于只读模式\n", path.c_str());
        return false;
    }
    uint8_t masterKey[fcp::crypto::kKeyLen] = {};
    if (secActive && sec.fullEnc) {
        if (!fcp::crypto::sessionKeyFor(path, 0, masterKey)) {
            dbgPrint("[fcp] 拒绝写入元数据: %s 全加密但会话无主密钥\n", path.c_str());
            return false;
        }
    }
    {
        int sIdx = zipFindFile(entries, "stack.xml");
        if (sIdx >= 0) {
            std::vector<uint8_t> xb;
            if (!extractPlainEntry(data, size, entries, sIdx, path, xb)) {
                dbgPrint("[fcp] 拒绝写入元数据: %s stack.xml加密未解锁\n", path.c_str());
                return false;
            }
            std::string stackXml(xb.begin(), xb.end());
            int fv = compat::stackXmlFccVersion(stackXml);
            if (compat::fcpReadOnly(fv)) {
                dbgPrint("[fcp] 拒绝写入元数据: %s 格式版本较新 fcc_version=%d "
                         "(本版支持 %d, 只读保护)\n", path.c_str(), fv,
                         compat::kFcpFormatVersion);
                return false;
            }
        }
    }

    // (#3038) 新写条目负载按会话策略加密(fullEnc→slot0; 否则明文)
    auto encNewPayload = [&](const std::string& text) -> std::vector<uint8_t> {
        if (secActive && sec.fullEnc) {
            auto enc = fcp::crypto::encryptEntryPayload(masterKey, 0,
                                                        (const uint8_t*)text.data(), text.size());
            if (!enc.empty()) return enc;   // 加密失败(理论不发生)回退明文
        }
        return std::vector<uint8_t>(text.begin(), text.end());
    };

    // 收集全部条目(解压后的原始字节), 替换/插入/删除目标条目
    FcpSaveCtx ctx;
    for (auto& e : entries) {
        bool replaced = false;
        for (auto& kv : setEntries) {
            if (e.name == kv.first) {
                FcpOutEntry ne;
                ne.name = e.name;
                ne.data = encNewPayload(kv.second);
                ne.crc32_val = fcpCrc32(ne.data.data(), ne.data.size());
                ctx.entries.push_back(std::move(ne));
                replaced = true;
                break;
            }
        }
        if (replaced) continue;
        bool removed = false;
        for (auto& rn : removeNames) {
            if (e.name == rn) { removed = true; break; }
        }
        if (removed) continue;
        auto eb = zipExtractFile(data, size, e);
        if (eb.empty() && e.uncompressedSize > 0) return false;   // 条目损坏: 不破坏原文件
        FcpOutEntry ne;
        ne.name = e.name;
        ne.data = std::move(eb);   // (#3038) FCE密文条目原样透传(不解不重加密)
        ne.crc32_val = e.crc32_val;
        ctx.entries.push_back(std::move(ne));
    }
    // 尾部追加容器中不存在的待插入条目
    for (auto& kv : setEntries) {
        if (zipFindFile(entries, kv.first) < 0) {
            FcpOutEntry ne;
            ne.name = kv.first;
            ne.data = encNewPayload(kv.second);
            ne.crc32_val = fcpCrc32(ne.data.data(), ne.data.size());
            ctx.entries.push_back(std::move(ne));
        }
    }
    // 先写临时文件再原子替换(防写失败破坏原文件)
    std::string tmpPath = path + ".tmpmeta";
    if (!fcpWriteZipFile(tmpPath, ctx.entries)) return false;
    std::error_code ec;
    fs::rename(fs::u8path(tmpPath), fs::u8path(path), ec);
    if (ec) {
        // Windows下rename到已存在目标可能失败: 先删目标
        fs::remove(fs::u8path(path), ec);
        ec.clear();
        fs::rename(fs::u8path(tmpPath), fs::u8path(path), ec);
        if (ec) {
            fs::remove(fs::u8path(tmpPath), ec);
            return false;
        }
    }
    return true;
}

// ============================================================================
// (#3058) overlay落盘实现 — 原位槽位更新 / 尾部追加更新 / 后台worker
// ============================================================================

// 原位槽位更新: 覆写条目数据 + 本地头CRC(lho+14) + 中央目录CRC(cdPos+16)。
// 条目长度不变(负载已填充至槽位原长), 其余字段无需改动。
static bool fcpPatchSlot(FcpFileHandle h, uint64_t dataOff, uint64_t lho,
                         uint64_t cdPos, const std::vector<uint8_t>& payload,
                         uint32_t newCrc) {
    if (!fcpPwriteAt(h, dataOff, payload.data(), payload.size())) return false;
    uint8_t crc4[4] = { (uint8_t)(newCrc & 0xFF), (uint8_t)((newCrc >> 8) & 0xFF),
                        (uint8_t)((newCrc >> 16) & 0xFF), (uint8_t)((newCrc >> 24) & 0xFF) };
    if (!fcpPwriteAt(h, lho + 14, crc4, 4)) return false;
    if (!fcpPwriteAt(h, cdPos + 16, crc4, 4)) return false;
    return true;
}

struct FcpAppendOp {
    std::string name;                 // 目标条目名
    std::vector<uint8_t> payload;     // insert新负载(已填充/加密); delete时忽略
    bool insert = true;               // false=从目录移除(本地字节留作死空间)
};

// 尾部追加更新: ①追加insert条目本地记录 ②重建中央目录(保留记录从映射原样
// 透传, 剔除ops目标+dropNames; patched记录CRC随写修正 — 与本次in-place补丁
// 一致) ③追加新EOCD。起点=旧文件末尾(旧EOCD在新EOCD落位前保持有效→崩溃安全)。
static bool fcpAppendZipUpdate(FcpFileHandle h, const uint8_t* data, size_t size,
                               const std::vector<FcpCdRecord>& cd,
                               const std::vector<FcpAppendOp>& ops,
                               const std::vector<std::string>& dropNames,
                               const std::map<std::string, uint32_t>& patched) {
    uint64_t endOff = size;
    struct Appended { std::string name; uint64_t localOff; uint32_t crc; uint32_t len; };
    std::vector<Appended> appended;
    for (const auto& op : ops) {
        if (!op.insert) continue;
        Appended a;
        a.name = op.name;
        a.localOff = endOff;
        a.len = (uint32_t)op.payload.size();
        a.crc = fcpCrc32(op.payload.data(), op.payload.size());
        std::vector<uint8_t> hdr;
        writeU32(hdr, 0x04034b50);
        writeU16(hdr, 20); writeU16(hdr, 0); writeU16(hdr, 0);   // STORED
        writeU16(hdr, 0); writeU16(hdr, 0);
        writeU32(hdr, a.crc);
        writeU32(hdr, a.len); writeU32(hdr, a.len);
        writeU16(hdr, (uint16_t)op.name.size()); writeU16(hdr, 0);
        if (!fcpPwriteAt(h, endOff, hdr.data(), hdr.size())) return false;
        endOff += hdr.size();
        if (!fcpPwriteAt(h, endOff, op.name.data(), op.name.size())) return false;
        endOff += op.name.size();
        if (!fcpPwriteAt(h, endOff, op.payload.data(), op.payload.size())) return false;
        endOff += op.payload.size();
        appended.push_back(std::move(a));
    }
    uint64_t cdStart = endOff;
    uint32_t nRecords = 0;
    for (const auto& r : cd) {
        bool skip = false;
        for (const auto& op : ops)
            if (op.name == r.e.name) { skip = true; break; }
        if (!skip)
            for (const auto& dn : dropNames)
                if (dn == r.e.name) { skip = true; break; }
        if (skip) continue;
        size_t len = (size_t)(r.recEnd - r.cdPos);
        auto it = patched.find(r.e.name);
        if (it != patched.end()) {   // 本次已原位更新: 复制并修正记录CRC
            std::vector<uint8_t> rec(data + r.cdPos, data + r.recEnd);
            uint32_t c = it->second;
            rec[16] = (uint8_t)(c & 0xFF); rec[17] = (uint8_t)((c >> 8) & 0xFF);
            rec[18] = (uint8_t)((c >> 16) & 0xFF); rec[19] = (uint8_t)((c >> 24) & 0xFF);
            if (!fcpPwriteAt(h, endOff, rec.data(), rec.size())) return false;
            endOff += rec.size();
        } else {
            if (!fcpPwriteAt(h, endOff, data + r.cdPos, len)) return false;
            endOff += len;
        }
        nRecords++;
    }
    for (const auto& a : appended) {
        std::vector<uint8_t> rec;
        writeU32(rec, 0x02014b50);
        writeU16(rec, 20); writeU16(rec, 20);
        writeU16(rec, 0); writeU16(rec, 0); writeU16(rec, 0); writeU16(rec, 0);
        writeU32(rec, a.crc);
        writeU32(rec, a.len); writeU32(rec, a.len);
        writeU16(rec, (uint16_t)a.name.size());
        writeU16(rec, 0); writeU16(rec, 0); writeU16(rec, 0); writeU16(rec, 0);
        writeU32(rec, 0);
        writeU32(rec, (uint32_t)a.localOff);
        if (!fcpPwriteAt(h, endOff, rec.data(), rec.size())) return false;
        endOff += rec.size();
        // 记录名必须紧随46字节头(与fcpWriteZipFile同构; 漏写会让后续解析错位)
        if (!fcpPwriteAt(h, endOff, a.name.data(), a.name.size())) return false;
        endOff += a.name.size();
        nRecords++;
    }
    if (nRecords > 0xFFFF || endOff > 0xFFFFFFFFULL) return false;   // u32/u16越界(现存约束)
    uint64_t cdEnd = endOff;
    std::vector<uint8_t> eocd;
    writeU32(eocd, 0x06054b50);
    writeU16(eocd, 0); writeU16(eocd, 0);
    writeU16(eocd, (uint16_t)nRecords);
    writeU16(eocd, (uint16_t)nRecords);
    writeU32(eocd, (uint32_t)(cdEnd - cdStart));
    writeU32(eocd, (uint32_t)cdStart);
    writeU16(eocd, 0);
    if (!fcpPwriteAt(h, cdEnd, eocd.data(), eocd.size())) return false;
    return true;
}

// 落盘失败(可重试): 记退避(0.5s起步指数递增, 上限32s), 首败打日志防刷屏
static bool fcpMetaFail(const std::string& path, const char* why) {
    std::lock_guard<std::mutex> lk(s_metaOvMtx);
    auto it = s_metaOverlay.find(path);
    if (it == s_metaOverlay.end()) return false;
    it->second.failCount++;
    int shift = it->second.failCount < 1 ? 0 : (it->second.failCount > 6 ? 6 : it->second.failCount);
    it->second.nextTry = std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(500 << shift);
    if (it->second.failCount == 1)
        dbgPrint("[fcp] (#3058) 元数据落盘失败(退避重试): %s — %s\n", path.c_str(), why);
    return false;
}

// 永久拒绝(只读模式/版本保护/非fcp): 丢弃pending(语义同旧同步写失败)
static bool fcpMetaDrop(const std::string& path, const char* why) {
    std::lock_guard<std::mutex> lk(s_metaOvMtx);
    s_metaOverlay.erase(path);
    dbgPrint("[fcp] (#3058) 元数据写入被拒绝(丢弃内存副本): %s — %s\n", path.c_str(), why);
    return false;
}

// 单路径落盘: 校验(与writeFcpZipEntries同口径) → 逐槽原位/追加 → 成功后
// 按gen清场(gen变化=并发有新写入, 保留待下轮)。返回true=本轮无遗留待写。
static bool fcpMetaFlushOne(const std::string& path) {
    FcpPendingMeta pm;
    {
        std::lock_guard<std::mutex> lk(s_metaOvMtx);
        auto it = s_metaOverlay.find(path);
        if (it == s_metaOverlay.end()) return true;
        if (std::chrono::steady_clock::now() < it->second.nextTry) return false;
        pm = it->second;
    }
    FileWriteGuard wg;   // 退出守卫覆盖实际写盘窗口(file_write_guard)
    std::shared_ptr<std::mutex> wm = fcpWriteMutexFor(path);
    std::lock_guard<std::mutex> wl(*wm);

    MappedFile mapped;
    if (!mapped.open(path) || !mapped.ok() || mapped.size() == 0)
        return fcpMetaFail(path, "映射打开失败");
    const uint8_t* data = mapped.data();
    size_t size = mapped.size();

    auto entries = zipReadEntries(data, size);
    int mtIdx = zipFindFile(entries, "mimetype");
    if (mtIdx < 0) return fcpMetaDrop(path, "无mimetype(非fcp?)");
    auto mtb = zipExtractFile(data, size, entries[mtIdx]);
    if (std::string(mtb.begin(), mtb.end()) != kMimetype)
        return fcpMetaDrop(path, "mimetype不符");

    // (#3038) 安全策略 + P7 版本保护(同writeFcpZipEntries红线)
    fcp::crypto::DocSecurity sec;
    bool secActive = fcp::crypto::loadDocSecurity(path, &sec);
    if (secActive && sec.readOnly) return fcpMetaDrop(path, "只读模式(#15380)");
    bool encNow = secActive && sec.fullEnc;
    uint8_t masterKey[fcp::crypto::kKeyLen] = {};
    if (encNow && !fcp::crypto::sessionKeyFor(path, 0, masterKey))
        return fcpMetaFail(path, "fullEnc无会话主密钥");
    {
        int sIdx = zipFindFile(entries, "stack.xml");
        if (sIdx >= 0) {
            std::vector<uint8_t> xb;
            if (!extractPlainEntry(data, size, entries, sIdx, path, xb))
                return fcpMetaFail(path, "stack.xml加密未解锁");
            int fv = compat::stackXmlFccVersion(std::string(xb.begin(), xb.end()));
            if (compat::fcpReadOnly(fv))
                return fcpMetaDrop(path, "格式版本较新只读保护(P7)");
        }
    }

    std::vector<FcpCdRecord> cd;
    uint64_t eocdPos = 0;
    if (!fcpParseCentralDir(data, size, cd, eocdPos))
        return fcpMetaFail(path, "中央目录解析失败");
    (void)eocdPos;
    auto findRec = [&](const char* nm) -> const FcpCdRecord* {
        for (const auto& r : cd) if (r.e.name == nm) return &r;
        return nullptr;
    };

    FcpFileHandle h = fcpOpenWriteHandle(path);
    if (h == kFcpFileInvalid) return fcpMetaFail(path, "写打开失败(文件占用/只读属性)");

    bool metaDone = false, histDone = false;
    std::vector<FcpAppendOp> ops;
    std::vector<std::string> drops;
    std::map<std::string, uint32_t> patched;

    // 单槽规划: 空文本=删除; 装得下=原位; 否则=追加(8K对齐预留容量)
    auto planSlot = [&](const char* entryName, const std::string& text, bool& done) {
        if (done) return;
        const FcpCdRecord* rec = findRec(entryName);
        if (text.empty()) {
            if (!rec) { done = true; return; }   // 本无条目=目标已满足
            ops.push_back({entryName, {}, false});
            return;
        }
        if (rec && rec->e.compressionMethod == 0) {
            uint32_t slot = rec->e.compressedSize;
            size_t plainCap = encNow ? (slot >= kFceOverhead ? slot - kFceOverhead : 0) : slot;
            if (text.size() <= plainCap) {
                auto payload = fcpBuildPaddedPayload(text, slot, encNow, masterKey);
                uint64_t lho = rec->e.localHeaderOffset;
                if (!payload.empty() && lho + 30 <= size &&
                    data[lho]==0x50 && data[lho+1]==0x4b && data[lho+2]==0x03 && data[lho+3]==0x04) {
                    uint16_t nl = (uint16_t)(data[lho+26] | (data[lho+27] << 8));
                    uint16_t el = (uint16_t)(data[lho+28] | (data[lho+29] << 8));
                    uint64_t dOff = lho + 30 + nl + el;
                    if (dOff + slot <= size) {
                        uint32_t crc = fcpCrc32(payload.data(), payload.size());
                        if (fcpPatchSlot(h, dOff, lho, rec->cdPos, payload, crc)) {
                            patched[entryName] = crc;
                            done = true;
                            return;
                        }
                    }
                }
            }
        }
        size_t plainCap2 = ((text.size() + 1 + 8191) / 8192) * 8192;   // 8K对齐(增长余量)
        size_t finalCap = encNow ? plainCap2 + kFceOverhead : plainCap2;
        auto payload = fcpBuildPaddedPayload(text, finalCap, encNow, masterKey);
        if (payload.empty()) return;   // 加密失败(理论不发生): 留pending重试
        ops.push_back({entryName, std::move(payload), true});
    };

    if (pm.hasMeta) {
        planSlot(kFcpMetaEntry, pm.meta, metaDone);
        // 旧档遗留"metadata.json"条目: 写元数据即移除(语义同旧整包重写)。
        // 存在则记删除op → 强制走追加路径重建目录(仅此一次, 之后走原位)。
        if (findRec(kFcpMetaEntryLegacy))
            ops.push_back({kFcpMetaEntryLegacy, {}, false});
    }
    if (pm.hasHistory) planSlot(kFcpHistoryEntry, pm.history, histDone);

    bool ok = metaDone && histDone;
    if (!ops.empty()) {
        if (fcpAppendZipUpdate(h, data, size, cd, ops, drops, patched)) {
            for (const auto& op : ops) {
                if (op.name == kFcpMetaEntry) metaDone = true;
                else if (op.name == kFcpHistoryEntry) histDone = true;
            }
            ok = metaDone && histDone;
        } else {
            ok = false;
        }
    }
    if (ok) fcpFlushHandle(h);
    fcpCloseHandle(h);

    if (!ok) return fcpMetaFail(path, "条目写入失败");

    {
        std::lock_guard<std::mutex> lk(s_metaOvMtx);
        auto it = s_metaOverlay.find(path);
        if (it != s_metaOverlay.end()) {
            if (metaDone && it->second.metaGen == pm.metaGen) {
                it->second.hasMeta = false; it->second.meta.clear();
            }
            if (histDone && it->second.histGen == pm.histGen) {
                it->second.hasHistory = false; it->second.history.clear();
            }
            it->second.failCount = 0;
            if (!it->second.hasMeta && !it->second.hasHistory) s_metaOverlay.erase(it);
        }
    }
    dbgPrint("[fcp] (#3058) 元数据落盘: %s (meta=%s hist=%s)\n", path.c_str(),
             metaDone ? (pm.meta.empty() ? "删除" : "已写") : "-",
             histDone ? (pm.history.empty() ? "删除" : "已写") : "-");
    return true;
}

// 后台落盘线程(惰性启动, detach: 退出由flushFcpMetaWrites兜底后进程终止)
static void fcpMetaWorkerLoop() {
    for (;;) {
        std::unique_lock<std::mutex> lk(s_metaOvMtx);
        s_metaOvCv.wait_for(lk, std::chrono::milliseconds(500),
                            [] { return !s_metaOverlay.empty(); });
        if (s_metaOverlay.empty()) continue;
        lk.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(400));  // 去抖合并连击(R键连按等)
        std::vector<std::string> paths;
        {
            std::lock_guard<std::mutex> lk2(s_metaOvMtx);
            auto now = std::chrono::steady_clock::now();
            for (auto& kv : s_metaOverlay)
                if (now >= kv.second.nextTry) paths.push_back(kv.first);
        }
        for (const auto& p : paths) fcpMetaFlushOne(p);
    }
}
static void fcpMetaWorkerEnsure() {
    static std::once_flag once;
    std::call_once(once, [] { std::thread(fcpMetaWorkerLoop).detach(); });
}

static void fcpMetaQueue(const std::string& path, bool isMeta, std::string text) {
    {
        std::lock_guard<std::mutex> lk(s_metaOvMtx);
        auto& pm = s_metaOverlay[path];
        if (isMeta) { pm.meta = std::move(text); pm.hasMeta = true; pm.metaGen++; }
        else { pm.history = std::move(text); pm.hasHistory = true; pm.histGen++; }
        pm.failCount = 0;
        pm.nextTry = {};   // 新写入立即重试(退避复位)
    }
    fcpMetaWorkerEnsure();
    s_metaOvCv.notify_all();
}

bool flushFcpMetaWrites(int waitMs, const std::string& onlyPath) {
    {
        std::lock_guard<std::mutex> lk(s_metaOvMtx);
        for (auto& kv : s_metaOverlay)
            if (onlyPath.empty() || kv.first == onlyPath) {
                kv.second.nextTry = {};
                kv.second.failCount = 0;
            }
    }
    s_metaOvCv.notify_all();
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(waitMs > 0 ? waitMs : 10000);
    for (;;) {
        // 本线程直接参与落盘(与worker经路径互斥协同, 重复flush幂等)
        std::vector<std::string> paths;
        {
            std::lock_guard<std::mutex> lk(s_metaOvMtx);
            auto now = std::chrono::steady_clock::now();
            for (auto& kv : s_metaOverlay)
                if ((onlyPath.empty() || kv.first == onlyPath) && now >= kv.second.nextTry)
                    paths.push_back(kv.first);
        }
        for (const auto& p : paths) fcpMetaFlushOne(p);
        bool pendingLeft = false;
        {
            std::lock_guard<std::mutex> lk(s_metaOvMtx);
            for (auto& kv : s_metaOverlay)
                if (onlyPath.empty() || kv.first == onlyPath) { pendingLeft = true; break; }
        }
        if (!pendingLeft) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

// (#3036) 路径是否.fcc工程(大小写不敏感扩展名判定)
bool isFccPath(const std::string& path) {
    const char* kExt = ".fcc";
    const size_t el = 4;
    if (path.size() < el) return false;
    const char* tail = path.c_str() + (path.size() - el);
    return _stricmp(tail, kExt) == 0;
}

// (#3058) 更新FCP容器元数据: 只写内存overlay立即返回(µs级), 后台线程去抖
// 落盘(原位槽位/尾部追加, 零临时文件)。写".fcc.json"条目并移除旧
// "metadata.json"条目; metaJson为空=删除元数据条目。
// P7盖章(format_version)在入队前完成, 落盘负载=盖章后文本。
bool writeFcpMetadata(const std::string& path, const std::string& metaJson) {
    if (path.empty()) return false;
    std::string stamped;
    compat::stampFcpMetadataFormatVersion(metaJson, stamped); // 失败原样透传(含空)
    fcpMetaQueue(path, true, std::move(stamped));
    return true;
}

// 轻量读FCP容器撤销/重做历史条目(".fcc.history.json")文本; 空串=无
std::string loadFcpHistory(const std::string& path) {
    // (#3058) 内存overlay优先(""=删除已排队)
    {
        std::lock_guard<std::mutex> lk(s_metaOvMtx);
        auto it = s_metaOverlay.find(path);
        if (it != s_metaOverlay.end() && it->second.hasHistory)
            return it->second.history;
    }
    MappedFile mapped;   // (#3058) 映射零拷贝(同loadFcpMetadata, 免整文件RAM读)
    std::vector<uint8_t> fileBytes;
    const uint8_t* data = nullptr;
    size_t size = 0;
    if (mapped.open(path) && mapped.ok() && mapped.size() > 0) {
        data = mapped.data(); size = mapped.size();
    } else {
        if (!readFileBytesImpl(path, fileBytes) || fileBytes.empty()) return "";
        data = fileBytes.data(); size = fileBytes.size();
    }
    auto entries = zipReadEntries(data, size);
    int mtIdx = zipFindFile(entries, "mimetype");
    if (mtIdx < 0) return "";
    auto mtb = zipExtractFile(data, size, entries[mtIdx]);
    std::string mt(mtb.begin(), mtb.end());
    if (mt != kMimetype) return "";
    int hIdx = zipFindFile(entries, kFcpHistoryEntry);
    if (hIdx < 0) return "";
    std::vector<uint8_t> hb;   // (#3038) FCE历史条目解密(无密钥→空)
    if (!extractPlainEntry(data, size, entries, hIdx, path, hb)) return "";
    return std::string(hb.begin(), hb.end());
}

// (#3058) 替换/删除FCP容器撤销/重做历史条目: 只写内存overlay立即返回(µs级),
// 后台线程去抖落盘。historyJson为空=删除条目(栈全空, 无历史)。
// 磁盘失败由worker退避重试(滞留内存不丢), 不影响返回值。
bool writeFcpHistory(const std::string& path, const std::string& historyJson) {
    if (path.empty()) return false;
    fcpMetaQueue(path, false, historyJson);
    return true;
}

// (#3038) security.bin 独立落盘 — 只替换该条目(明文安全头), 其余条目字节级透传。
// 不做 stack.xml 版本/加密解锁判定: 安全头恒明文可读, 加密档的只读/加密开关
// 必须能在"未解全档"状态下改动(fullEnc档其余条目原样透传, 不受影响)。
// secBytes 空 = 删除安全头条目(加密设定全部移除)。
bool writeFcpSecurityEntry(const std::string& path, const std::vector<uint8_t>& secBytes) {
    // (#3058) 路径写互斥: 与后台元数据落盘/其他整文件重写串行
    std::shared_ptr<std::mutex> wm = fcpWriteMutexFor(path);
    std::lock_guard<std::mutex> wl(*wm);
    MappedFile mapped;
    std::vector<uint8_t> fileBytes;
    const uint8_t* data = nullptr;
    size_t size = 0;
    if (mapped.open(path) && mapped.ok() && mapped.size() > 0) {
        data = mapped.data(); size = mapped.size();
    } else {
        if (!readFileBytesImpl(path, fileBytes) || fileBytes.empty()) return false;
        data = fileBytes.data(); size = fileBytes.size();
    }
    auto entries = zipReadEntries(data, size);
    int mtIdx = zipFindFile(entries, "mimetype");
    if (mtIdx < 0) return false;
    auto mtb = zipExtractFile(data, size, entries[mtIdx]);
    std::string mt(mtb.begin(), mtb.end());
    if (mt != kMimetype) return false;

    FcpSaveCtx ctx;
    for (size_t i = 0; i < entries.size(); i++) {
        const auto& e = entries[i];
        if (e.name == crypto::kSecurityEntry) continue;   // 旧头丢弃(新头紧跟mimetype)
        auto eb = zipExtractFile(data, size, e);
        if (eb.empty() && e.uncompressedSize > 0) return false;   // 条目损坏: 不破坏原文件
        FcpOutEntry ne;
        ne.name = e.name;
        ne.data = std::move(eb);   // FCE密文条目原样透传
        ne.crc32_val = e.crc32_val;
        ctx.entries.push_back(std::move(ne));
        if ((int)i == mtIdx && !secBytes.empty()) {
            FcpOutEntry se;
            se.name = crypto::kSecurityEntry;
            se.data = secBytes;
            se.crc32_val = fcpCrc32(se.data.data(), se.data.size());
            ctx.entries.push_back(std::move(se));
        }
    }

    std::string tmpPath = path + ".tmpsec";
    if (!fcpWriteZipFile(tmpPath, ctx.entries)) return false;
    std::error_code ec;
    fs::rename(fs::u8path(tmpPath), fs::u8path(path), ec);
    if (ec) {
        fs::remove(fs::u8path(path), ec);
        ec.clear();
        fs::rename(fs::u8path(tmpPath), fs::u8path(path), ec);
        if (ec) {
            fs::remove(fs::u8path(tmpPath), ec);
            return false;
        }
    }
    fcp::crypto::markSaved(path);   // 磁盘与会话安全头对齐(密钥按salt保留)
    return true;
}


// ============================================================================
// 轻量读FCP全部用户元数据条目(零像素解码) — 看图/预览音频自动播放判定用
// 只读 mimetype + metadata/manifest.json + metadata/data/N, 不解码任何图层像素
// ============================================================================
bool loadFcpMetadataItems(const std::string& path, std::vector<FcpMetadataItem>& outItems) {
    outItems.clear();
    std::vector<uint8_t> bytes;
    if (!readFileBytesImpl(path, bytes) || bytes.empty()) return false;
    auto entries = zipReadEntries(bytes.data(), bytes.size());
    int mtIdx = zipFindFile(entries, "mimetype");
    if (mtIdx < 0) return false;                                  // 非ZIP/无mimetype
    auto mtb = zipExtractFile(bytes.data(), bytes.size(), entries[mtIdx]);
    std::string mt(mtb.begin(), mtb.end());
    if (mt != kMimetype) return false;                             // 非fcp容器(image/x-fcp)
    return parseMetadataItemsFromZip(bytes.data(), bytes.size(), entries, outItems, path); // true=解析成功(可能0条目) (#3038 keyPath=path)
}


// ============================================================================
// 动画帧元数据(纯stack.xml文本解析, 零像素解码)
// ============================================================================
bool loadFcpFrameMetas(const std::string& path,
                       std::vector<FcpFrameMeta>& outMetas,
                       std::string& outSeqEntry) {
    outMetas.clear();
    outSeqEntry.clear();
    // mmap优先(20G大文件零读入), 失败回退readFileBytes
    MappedFile mapped;
    std::vector<uint8_t> fileBytes;
    const uint8_t* data = nullptr;
    size_t size = 0;
    if (mapped.open(path) && mapped.ok() && mapped.size() > 0) {
        data = mapped.data();
        size = mapped.size();
    } else {
        if (!readFileBytesImpl(path, fileBytes) || fileBytes.empty()) return false;
        data = fileBytes.data();
        size = fileBytes.size();
    }
    auto entries = zipReadEntries(data, size);
    int mtIdx = zipFindFile(entries, "mimetype");
    if (mtIdx < 0) return false;
    auto mtb = zipExtractFile(data, size, entries[mtIdx]);
    std::string mt(mtb.begin(), mtb.end());
    if (mt != kMimetype) return false;
    int sIdx = zipFindFile(entries, "stack.xml");
    if (sIdx < 0) return false;
    std::vector<uint8_t> xb;   // (#3038) FCE stack.xml解密(全加密未解锁→false)
    if (!extractPlainEntry(data, size, entries, sIdx, path, xb)) return false;
    std::string stackXml(xb.begin(), xb.end());

    // 逐<layer .../>标签解析动画帧属性(与parseLayeredImpl相同的文本扫描)
    size_t searchPos = 0;
    while (true) {
        auto layerPos = stackXml.find("<layer", searchPos);
        if (layerPos == std::string::npos) break;
        auto layerEnd = stackXml.find("/>", layerPos);
        if (layerEnd == std::string::npos) break;
        std::string tag = stackXml.substr(layerPos, layerEnd - layerPos + 2);
        searchPos = layerEnd + 2;
        if (tag.find("fcc_anim_frame=\"1\"") == std::string::npos) continue;
        FcpFrameMeta fm;
        // (#15188根修) 属性名边界精确匹配: 前置空格+key+=" — 朴素 find("x=\"")
        // 会命中 fcc_anim_idx="N" 尾部的 x=", 返回帧号N → offX=N(层右移N像素,
        // 左侧N像素露底=播放左侧动态残缺0~30px根因)
        auto getAttr = [&](const char* key) -> std::string {
            std::string pat = std::string(" ") + key + "=\"";
            auto p = tag.find(pat);
            if (p == std::string::npos) return "";
            auto e = tag.find('"', p + pat.size());
            if (e == std::string::npos) return "";
            return tag.substr(p + pat.size(), e - p - pat.size());
        };
        fm.src = getAttr("src");
        auto dur = getAttr("fcc_frame_dur");
        if (!dur.empty()) fm.durSec = std::atoi(dur.c_str()) / 1000.0;
        if (fm.durSec <= 0) fm.durSec = 0.1;
        auto interp = getAttr("fcc_frame_interp");
        if (!interp.empty()) fm.interp = std::atoi(interp.c_str());
        // (#3067 F5) SMIL参数集(像素播放链: 样条缓动/有限循环; 空格/逗号容错)
        {
            auto sp = getAttr("fcc_frame_spline");
            if (!sp.empty()) {
                std::vector<float> ns;
                if (svganim::parseNums(sp, ns) && ns.size() == 4)
                    for (int i = 0; i < 4; ++i) fm.spline[i] = ns[i];
            }
        }
        {
            auto rep = getAttr("fcc_frame_repeat");
            if (!rep.empty()) fm.repeat = std::atoi(rep.c_str());
            if (fm.repeat == 0) fm.repeat = -1;   // 0非法→无限
        }
        auto op = getAttr("opacity");
        if (!op.empty()) fm.opacity = (float)std::atof(op.c_str());
        auto idx = getAttr("fcc_anim_idx");
        if (!idx.empty()) fm.frameIdx = std::atoi(idx.c_str());
        auto ox = getAttr("x");   // (#2974) 帧内多层合成摆放(独立条目帧层)
        if (!ox.empty()) fm.offX = std::atoi(ox.c_str());
        auto oy = getAttr("y");
        if (!oy.empty()) fm.offY = std::atoi(oy.c_str());
        // (#3046) 帧层offset偏移折算进有效摆放(播放合成=编辑器同口径)
        float fxo = 0.f, fyo = 0.f;
        if (compat::parseFccOffAttrs(tag, fxo, fyo)) {
            fm.offX += (int)std::lroundf(fxo);
            fm.offY += (int)std::lroundf(fyo);
        }
        if ((fm.src == kAnimSeqEntry || fm.src == kAnimSeqEntryAvif) &&
            outSeqEntry.empty())
            outSeqEntry = fm.src;
        outMetas.push_back(std::move(fm));
    }
    return !outMetas.empty();
}

// ============================================================================
// (#3036) 图片有效元数据JSON文本(元数据统一读入口)
// 普通图片→{dir}/.fcc_cache/{name}.fcc.json sidecar;
// .fcc文件→容器".fcc.json"条目(#15375 不兼容老数据: 不读遗留sidecar)。
// 返回空串 = 无
// ============================================================================
static std::string readSidecarTextFile(const std::string& imagePath) {
    if (imagePath.empty()) return "";
    size_t pos = imagePath.find_last_of("\\/");
    std::string dir = (pos != std::string::npos) ? imagePath.substr(0, pos) : "";
    std::string fname = (pos != std::string::npos) ? imagePath.substr(pos + 1) : imagePath;
    std::string cachePath = (dir.empty() ? ".fcc_cache" : dir + "/.fcc_cache") + "/" + fname + ".fcc.json";

    std::ifstream jf;
#ifdef _WIN32
    {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, cachePath.c_str(), -1, nullptr, 0);
        if (wlen <= 1) return "";
        std::wstring wpath(wlen - 1, 0);
        MultiByteToWideChar(CP_UTF8, 0, cachePath.c_str(), -1, wpath.data(), wlen);
        jf.open(wpath);
    }
#else
    jf.open(cachePath);
#endif
    if (!jf) return "";
    std::string content((std::istreambuf_iterator<char>(jf)), std::istreambuf_iterator<char>());
    return content;
}

std::string readEffectiveFccJson(const std::string& imagePath) {
    if (imagePath.empty()) return "";
    if (isFccPath(imagePath)) return loadFcpMetadata(imagePath);
    return readSidecarTextFile(imagePath);
}

} // namespace fcp
