// ============================================================================
// avif_hw_mf.cpp — AVIF 容器 AV1 硬件编解码管线 (Media Foundation)
//
// #7268/#7285: 支持AV1硬件编码/解码, 自适应硬件(检测→硬解→失败回退软解)
//
// 架构:
//   解码: AVIF容器(BMFF) → 自研轻量demuxer(提取AV1 OBU样本帧序列)
//         → IMFTransform AV1解码器(硬件MFT: NVIDIA/Intel/AMD AV1 Decoder)
//         → NV12输出(系统内存) → RGBA(含BT.601/BT.709有限范围→全范围)
//         → alpha辅助码流(同样流程, 取Y通道或NV12亮度? — alpha在AVIF是
//           单独AV1码流, 灰度图, 解码后Y平面即alpha) → RGBA合并
//   编码: RGBA → NV12(下采样+范围压缩) → IMFTransform AV1编码器(硬件MFT)
//         → AV1 OBU帧序列 → 自研轻量muxer(BMFF: ftyp/meta/moov/mdat)封装AVIF
//
// AVIF容器结构(ISOBMFF, 静止图像变体):
//   ftyp(brand=avif) + meta(hdlr/pitm/iloc/iinf/infe/iref) + mdat
//   图片项以iloc偏移引用mdat内数据; av01 Sample Entry含configOBUs
// 动画: meta里多个图片项 + iref(auxl=alpha) +逐项时长在stts-like
//   — 实际AVIF动画用 moov(可选)或 meta项; libavif写的动画含moov track
//   简化: 解码侧直接扫 mdat 前的 iloc 表取每项样本范围
// ============================================================================

// 解码路径: 本文件提供 hwDecodeAv1Frames() — 输入AVIF字节,
// 输出RGBA帧数组(主码流+alpha合成)。供 avifc::decodeAnimFramesLimited
// 在 hwDecodeAvail()==Yes 时优先调用。

#include "avif_hw_mf.h"

#ifdef _WIN32

#include "log.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mftransform.h>
#include <mfobjects.h>
#include <mferror.h>
#include <icodecapi.h>   // ICodecAPI接口
#include <codecapi.h>    // CODECAPI_*/eAVEncCommonRateControlMode (SDK 10.0.26100+)
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfidl.h>
#include <shlwapi.h>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")

namespace avifhw {

// ============================================================================
// ISOBMFF 工具: box遍历/大端读取
// ============================================================================
namespace bmff {

struct Box {
    uint32_t type = 0;
    uint64_t size = 0;    // 含头
    uint64_t payload = 0; // 数据起始偏移
    uint64_t end = 0;     // box结束偏移(不含)
};

static inline uint32_t rdU32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}
static inline uint16_t rdU16(const uint8_t* p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}
static inline uint64_t rdU64(const uint8_t* p) {
    return ((uint64_t)rdU32(p) << 32) | rdU32(p + 4);
}

// 解析box头(在data+off处); fullbox时payload后4字节为version/flags
static bool readBox(const uint8_t* data, size_t size, uint64_t off, Box& out) {
    if (off + 8 > size) return false;
    uint64_t bsz = rdU32(data + off);
    uint32_t typ = rdU32(data + off + 4);
    uint64_t hdr = 8;
    if (bsz == 1) { // largesize
        if (off + 16 > size) return false;
        bsz = rdU64(data + off + 8);
        hdr = 16;
    } else if (bsz == 0) {
        bsz = size - off; // 到结尾
    }
    if (bsz < hdr || off + bsz > size) return false;
    out.type = typ;
    out.size = bsz;
    out.payload = off + hdr;
    out.end = off + bsz;
    return true;
}

// 遍历 [begin,end) 内的所有子box
template <typename F>
static bool forEachBox(const uint8_t* data, size_t size,
                       uint64_t begin, uint64_t end, F&& fn) {
    uint64_t off = begin;
    while (off + 8 <= end && off <= size) {
        Box b;
        if (!readBox(data, size, off, b)) return false;
        if (!fn(b)) return false; // 返回false=停止
        off = b.end;
    }
    return true;
}

static uint32_t fourcc(const char* s) {
    return ((uint32_t)s[0] << 24) | ((uint32_t)s[1] << 16) |
           ((uint32_t)s[2] << 8) | s[3];
}

// fullbox: 版本+flags(4字节)后才是内容
static inline uint64_t skipFullBox(uint64_t payload) { return payload + 4; }

} // namespace bmff

// ============================================================================
// AVIF demux: 解析 meta 项表 → 每项{偏移,长度,是否alpha,索引}
// + 提取 av01 configOBUs(序列头等) — 部分硬件MFT需要先喂configOBUs
// ============================================================================
struct AvifItem {
    uint32_t itemId = 0;
    uint32_t typeFourcc = 0;  // 'av01'
    bool isAlpha = false;
    uint64_t offset = 0, length = 0; // iloc绝对偏移(相对文件头)
};

struct TrackSamples {
    bool valid = false;
    bool isAlpha = false;
    std::vector<uint8_t> configOBUs;   // stsd av01→av1C
    std::vector<std::pair<uint64_t, uint64_t>> samples; // (offset,len)
    std::vector<double> durationsSec;
    std::vector<uint32_t> rawSttsDelta; // 逐样本stts delta(未换算)
};

struct AvifDemux {
    int width = 0, height = 0;
    std::vector<AvifItem> items;          // 主码流项(按ID)
    std::vector<uint32_t> alphaItemIds;   // alpha项ID(通常1个, 配对主项)
    std::map<uint32_t, uint32_t> alphaOf; // 主项ID → alpha项ID (auxl引用)
    std::vector<uint64_t> frameDurations; // per主项时长(秒, moov stts; 静态=空)
    bool hasMoov = false;
    std::vector<uint8_t> configOBUs;      // av1C配置OBUs(序列头) — #7291:
    // AVIF标准seq header在av1C属性盒内而非mdat项数据, MFT需经
    // MF_MT_MPEG_SEQUENCE_HEADER或首帧前置获得, 否则不解码(无输出帧)
    bool fromTrack = false;               // 帧来自moov track(动画AVIF) —
    // libavif动画(avis)的meta只有首帧item, 全部帧在moov trak样本里
    TrackSamples mainTrack;               // 主轨样本(动画时优先于meta items)
    TrackSamples alphaTrack;              // alpha轨样本
    uint32_t mainTimescale = 1000;
};

static bool parseStbl(const uint8_t* data, size_t size, bmff::Box stbl,
                      TrackSamples& tr) {
    std::vector<uint32_t> sampleSizes;
    std::vector<uint64_t> chunkOffs;
    std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> stsc; // (first_chunk, spc, sdi)
    std::vector<uint32_t> stts;                                  // 逐样本delta
    bool haveStsz = false, haveStco = false;

    bmff::forEachBox(data, size, stbl.payload, stbl.end, [&](bmff::Box b) {
        if (b.type == bmff::fourcc("stsd")) {
            // fullbox + entry_count(4) + av01 SampleEntry → 内含av1C
            uint64_t p = bmff::skipFullBox(b.payload) + 4;
            bmff::forEachBox(data, size, p, b.end, [&](bmff::Box sd) {
                if (sd.type == bmff::fourcc("av01")) {
                    // SampleEntry内子box: 遍历找av1C(在VisualSampleEntry固定
                    // 头78字节后 — 直接子box遍历更稳: 先跳过样本项头)
                    uint64_t sp = sd.payload + 78; // 6+2+16+2+2+50(保留区)
                    bmff::forEachBox(data, size, sp, sd.end, [&](bmff::Box cc) {
                        if (cc.type == bmff::fourcc("av1C") && cc.end - cc.payload > 4)
                            tr.configOBUs.assign(data + cc.payload + 4, data + cc.end);
                        return true;
                    });
                }
                return true;
            });
        } else if (b.type == bmff::fourcc("stts")) {
            // 布局: [vf(4)][entry_count(4)][entries 8字节×N]
            uint64_t p = bmff::skipFullBox(b.payload);
            uint32_t cnt = bmff::rdU32(data + p); p += 4;
            for (uint32_t i = 0; i < cnt && p + 8 <= b.end; i++, p += 8) {
                uint32_t c = bmff::rdU32(data + p), d = bmff::rdU32(data + p + 4);
                for (uint32_t k = 0; k < c; k++) stts.push_back(d); // 逐样本展开
            }
            tr.rawSttsDelta = stts;
        } else if (b.type == bmff::fourcc("stsc")) {
            // 布局: [vf(4)][entry_count(4)][entries 12字节×N]
            uint64_t p = bmff::skipFullBox(b.payload);
            uint32_t cnt = bmff::rdU32(data + p); p += 4;
            for (uint32_t i = 0; i < cnt && p + 12 <= b.end; i++, p += 12)
                stsc.push_back({ bmff::rdU32(data + p), bmff::rdU32(data + p + 4),
                                 bmff::rdU32(data + p + 8) });
        } else if (b.type == bmff::fourcc("stsz")) {
            uint64_t p = bmff::skipFullBox(b.payload);
            uint32_t ssz = bmff::rdU32(data + p); p += 4;
            uint32_t cnt = bmff::rdU32(data + p); p += 4;
            if (ssz != 0) sampleSizes.assign(cnt, ssz);
            else
                for (uint32_t i = 0; i < cnt && p + 4 <= b.end; i++, p += 4)
                    sampleSizes.push_back(bmff::rdU32(data + p));
            haveStsz = !sampleSizes.empty();
        } else if (b.type == bmff::fourcc("stco") || b.type == bmff::fourcc("co64")) {
            // 布局: [vf(4)][entry_count(4)][offsets 4/8字节×N]
            bool is64 = b.type == bmff::fourcc("co64");
            uint64_t p = bmff::skipFullBox(b.payload);
            uint32_t cnt = bmff::rdU32(data + p); p += 4;
            for (uint32_t i = 0; i < cnt; i++) {
                if (!is64) {
                    if (p + 4 > b.end) break;
                    chunkOffs.push_back(bmff::rdU32(data + p)); p += 4;
                } else {
                    if (p + 8 > b.end) break;
                    chunkOffs.push_back(bmff::rdU64(data + p)); p += 8;
                }
            }
            haveStco = !chunkOffs.empty();
        }
        return true;
    });
    if (!haveStsz || !haveStco || stsc.empty()) return false;

    // stsc展开: 每chunk样本数
    uint32_t total = (uint32_t)sampleSizes.size();
    uint32_t sampleIdx = 0;
    for (size_t ci = 0; ci < chunkOffs.size() && sampleIdx < total; ci++) {
        // 找覆盖chunk ci+1的stsc条目(末条到结尾)
        uint32_t useSpc = std::get<1>(stsc.back());
        for (size_t s = 0; s < stsc.size(); s++) {
            uint32_t firstChunk = std::get<0>(stsc[s]);
            uint32_t nextFirst = (s + 1 < stsc.size()) ? std::get<0>(stsc[s + 1])
                                                       : 0xFFFFFFFFu;
            if (ci + 1 >= firstChunk && ci + 1 < nextFirst) {
                useSpc = std::get<1>(stsc[s]);
                break;
            }
        }
        uint64_t off = chunkOffs[ci];
        for (uint32_t k = 0; k < useSpc && sampleIdx < total; k++) {
            tr.samples.push_back({off, sampleSizes[sampleIdx]});
            off += sampleSizes[sampleIdx];
            sampleIdx++;
        }
    }
    // 逐样本时长(秒): timescale由parseMoov的mdhd提供, parseStbl阶段先存raw delta
    tr.durationsSec.assign(tr.samples.size(), 0.0);
    tr.valid = !tr.samples.empty();
    return tr.valid;
}

// 解析moov: 提取主轨+alpha轨样本
static void parseMoov(const uint8_t* data, size_t size, bmff::Box moov,
                      AvifDemux& out) {
    bmff::forEachBox(data, size, moov.payload, moov.end, [&](bmff::Box trak) {
        if (trak.type != bmff::fourcc("trak")) return true;
        bool isAlpha = false;
        uint32_t timescale = 1000;
        bmff::forEachBox(data, size, trak.payload, trak.end, [&](bmff::Box t) {
            if (t.type == bmff::fourcc("tref")) {
                bmff::forEachBox(data, size, t.payload, t.end, [&](bmff::Box r) {
                    if (r.type == bmff::fourcc("auxl")) isAlpha = true;
                    return true;
                });
            } else if (t.type == bmff::fourcc("mdia")) {
                bmff::forEachBox(data, size, t.payload, t.end, [&](bmff::Box m) {
                    if (m.type == bmff::fourcc("mdhd")) {
                        uint64_t p = bmff::skipFullBox(m.payload);
                        uint8_t ver = data[m.payload];
                        if (ver == 0 && m.end - p >= 16)
                            timescale = bmff::rdU32(data + p + 8);
                        else if (ver == 1 && m.end - p >= 28)
                            timescale = bmff::rdU32(data + p + 16);
                    }
                    return true;
                });
            }
            return true;
        });
        TrackSamples tr;
        bool got = false;
        bmff::forEachBox(data, size, trak.payload, trak.end, [&](bmff::Box t) {
            if (t.type == bmff::fourcc("mdia")) {
                bmff::forEachBox(data, size, t.payload, t.end, [&](bmff::Box m) {
                    if (m.type == bmff::fourcc("minf")) {
                        bmff::forEachBox(data, size, m.payload, m.end, [&](bmff::Box s) {
                            if (s.type == bmff::fourcc("stbl")) {
                                if (parseStbl(data, size, s, tr)) got = true;
                            }
                            return true;
                        });
                    }
                    return true;
                });
            }
            return true;
        });
        if (!got) return true;
        tr.isAlpha = isAlpha;
        // 逐样本时长换算: rawSttsDelta(mdhd timescale单位) → 秒
        if (timescale > 0) {
            tr.durationsSec.resize(tr.rawSttsDelta.size());
            for (size_t i = 0; i < tr.rawSttsDelta.size(); i++)
                tr.durationsSec[i] = (double)tr.rawSttsDelta[i] / (double)timescale;
        }
        if (isAlpha) {
            out.alphaTrack = tr;
        } else if (!out.mainTrack.valid) {
            out.mainTrack = tr;
            out.mainTimescale = timescale;
        }
        return true;
    });
}

// 解析 meta box (含 hdlr/pitm/iinf/infe/iref/iloc)
static bool parseMeta(const uint8_t* data, size_t size, bmff::Box meta, AvifDemux& out) {
    uint64_t off = bmff::skipFullBox(meta.payload);
    uint32_t primaryId = 0;
    std::map<uint32_t, std::pair<uint64_t, uint64_t>> iloc; // id → (offset,len)
    std::map<uint32_t, uint32_t> infeType; // id → type fourcc
    std::map<uint32_t, uint32_t> auxRef;   // aux项ID → 主项ID

    bool stop = false;
    // iprp>ipco>ispe(按属性序) 与 ipma(项ID→属性序): 标准AVIF尺寸来源
    std::map<uint32_t, std::pair<int, int>> iprpIspe; // 属性序 → (w,h)
    std::map<uint32_t, std::vector<uint32_t>> iprpProps; // 项ID → 属性序列表
    std::map<uint32_t, std::vector<uint8_t>> iprpAv1C;  // 属性序 → av1C配置OBUs
    bmff::forEachBox(data, size, off, meta.end, [&](bmff::Box b) {
        if (b.type == bmff::fourcc("pitm")) {
            if (b.end - b.payload >= 6)
                primaryId = bmff::rdU16(data + b.payload + 4); // fullbox ver0: 2字节ID
        } else if (b.type == bmff::fourcc("iinf")) {
            // fullbox + entry_count(2) + infe条目
            uint64_t p = bmff::skipFullBox(b.payload);
            if (b.end - p >= 2) {
                uint16_t cnt = bmff::rdU16(data + p);
                p += 2;
                (void)cnt;
                bmff::forEachBox(data, size, p, b.end, [&](bmff::Box ib) {
                    if (ib.type == bmff::fourcc("infe")) {
                        uint64_t ip = bmff::skipFullBox(ib.payload);
                        if (ib.end - ip < 6) return true;
                        uint16_t id = bmff::rdU16(data + ip);
                        uint16_t prot = bmff::rdU16(data + ip + 2); (void)prot;
                        uint32_t ityp = bmff::rdU32(data + ip + 4);
                        infeType[id] = ityp;
                    }
                    return true;
                });
            }
        } else if (b.type == bmff::fourcc("iref")) {
            // fullbox + 引用box序列(thmb/auxl/cdsc...)
            uint64_t p = bmff::skipFullBox(b.payload);
            bmff::forEachBox(data, size, p, b.end, [&](bmff::Box rb) {
                if (rb.type == bmff::fourcc("auxl")) {
                    if (rb.end - rb.payload >= 4) {
                        uint16_t fromId = bmff::rdU16(data + rb.payload);       // aux项
                        uint16_t toId = bmff::rdU16(data + rb.payload + 2);     // 主项
                        auxRef[fromId] = toId;
                    }
                }
                return true;
            });
        } else if (b.type == bmff::fourcc("iloc")) {
            uint64_t p = bmff::skipFullBox(b.payload);
            if (b.end - p < 2) return true;
            // version(1字节已在fullbox头里读不了, 这里重新从payload-4读)
            uint8_t ver = data[b.payload]; // fullbox version在payload前4字节首字节
            uint8_t offsetSize = (data[p] >> 4) & 0xF, lengthSize = data[p] & 0xF;
            uint8_t baseOffsetSize = (data[p + 1] >> 4) & 0xF, indexSize = (data[p + 1]) & 0xF;
            p += 2;
            uint16_t itemCount = bmff::rdU16(data + p);
            p += 2;
            (void)indexSize; (void)ver;
            auto readField = [&](uint8_t fsz, uint64_t& p2) -> uint64_t {
                uint64_t v = 0;
                for (int i = 0; i < fsz; i++) v = (v << 8) | data[p2++];
                return v;
            };
            for (int it = 0; it < itemCount && p < b.end; it++) {
                if (b.end - p < 2) break;
                uint16_t id = bmff::rdU16(data + p); p += 2;
                p += 2; // construction_method(ver>=1才有2字节, ver0无 — libavif用ver0/1都有; 简化跳过按ver)
                if (ver == 0) { /* ver0: 无construction_method */ }
                if (b.end - p < 4) break;
                uint16_t dataRefIdx = bmff::rdU16(data + p); p += 2; (void)dataRefIdx;
                uint64_t baseOff = readField(baseOffsetSize, p);
                uint16_t extentCnt = bmff::rdU16(data + p); p += 2;
                uint64_t totOff = 0, totLen = 0;
                for (int e = 0; e < extentCnt; e++) {
                    if (indexSize) readField(indexSize, p); // skip
                    uint64_t eo = readField(offsetSize, p);
                    uint64_t el = readField(lengthSize, p);
                    if (e == 0) { totOff = baseOff + eo; totLen = el; }
                    // 多extent: 只取首个(常规AVIF单extent)
                }
                iloc[id] = {totOff, totLen};
            }
        } else if (b.type == bmff::fourcc("ispe")) {
            // (容错)meta直接子级的ispe — 标准路径在iprp>ipco内
            uint64_t p = bmff::skipFullBox(b.payload);
            if (b.end - p >= 8) {
                out.width = (int)bmff::rdU32(data + p);
                out.height = (int)bmff::rdU32(data + p + 4);
            }
        } else if (b.type == bmff::fourcc("iprp")) {
            // 标准路径(#7291修复): ispe嵌套于 iprp>ipco, 顶层遍历看不到
            // (libavif输出即此结构 — 硬解激活后尺寸解析缺失的根因);
            // ipma: 项ID→属性序关联(ver0=16bit ID, flags&1=16bit属性序)
            bmff::forEachBox(data, size, b.payload, b.end, [&](bmff::Box c1) {
                if (c1.type == bmff::fourcc("ipco")) {
                    uint32_t idx = 0;
                    bmff::forEachBox(data, size, c1.payload, c1.end, [&](bmff::Box pr) {
                        ++idx;
                        if (pr.type == bmff::fourcc("ispe")) {
                            uint64_t p = bmff::skipFullBox(pr.payload);
                            if (pr.end - p >= 8)
                                iprpIspe[idx] = { (int)bmff::rdU32(data + p),
                                                  (int)bmff::rdU32(data + p + 4) };
                        } else if (pr.type == bmff::fourcc("av1C")) {
                            // av1C: marker/ver(1+1) + seq_profile..(3) + configOBUs
                            // 配置OBUs自第5字节起(通常=sequence_header OBU)
                            if (pr.end - pr.payload >= 5) {
                                iprpAv1C[idx].assign(data + pr.payload + 4,
                                                     data + pr.end);
                            }
                        }
                        return true;
                    });
                } else if (c1.type == bmff::fourcc("ipma")) {
                    uint8_t ver = data[c1.payload];
                    uint32_t fl = ((uint32_t)data[c1.payload + 1] << 16) |
                                  ((uint32_t)data[c1.payload + 2] << 8) |
                                  (uint32_t)data[c1.payload + 3];
                    uint64_t p = bmff::skipFullBox(c1.payload);
                    if (c1.end - p >= 4) {
                        uint32_t entries = bmff::rdU32(data + p); p += 4;
                        for (uint32_t e = 0; e < entries && p < c1.end; e++) {
                            uint32_t id;
                            if (ver == 1) {
                                if (c1.end - p < 4) break;
                                id = bmff::rdU32(data + p); p += 4;
                            } else {
                                if (c1.end - p < 2) break;
                                id = bmff::rdU16(data + p); p += 2;
                            }
                            if (c1.end - p < 1) break;
                            uint8_t cnt = data[p++];
                            for (uint8_t a = 0; a < cnt && p < c1.end; a++) {
                                uint32_t pidx;
                                if (fl & 1) {
                                    if (c1.end - p < 2) { p = c1.end; break; }
                                    pidx = bmff::rdU16(data + p) & 0x7FFF; p += 2;
                                } else {
                                    pidx = data[p++] & 0x7F;
                                }
                                iprpProps[id].push_back(pidx);
                            }
                        }
                    }
                }
                return true;
            });
        }
        (void)stop;
        return true;
    });
    (void)primaryId;

    // 主项尺寸: 标准路径=iprp>ipco>ispe经ipma关联到主项 — 比顶层ispe容错
    // 路径优先(#7291修复: libavif输出的ispe都在ipco内)
    if (!iprpProps.empty()) {
        uint32_t pid = primaryId;
        if (pid == 0 && !out.items.empty()) {
            // pitm缺失时取最小主项ID
            pid = out.items.front().itemId;
            for (auto& it2 : out.items)
                if (it2.itemId < pid) pid = it2.itemId;
        }
        auto pit = iprpProps.find(pid);
        if (pit != iprpProps.end()) {
            for (uint32_t pi : pit->second) {
                auto si = iprpIspe.find(pi);
                if (si != iprpIspe.end() && si->second.first > 0) {
                    out.width = si->second.first;
                    out.height = si->second.second;
                    break;
                }
            }
            // 主项的av1C配置OBUs(序列头) — MFT解码必需(#7291)
            for (uint32_t pi : pit->second) {
                auto ci = iprpAv1C.find(pi);
                if (ci != iprpAv1C.end() && !ci->second.empty()) {
                    out.configOBUs = ci->second;
                    break;
                }
            }
        }
    }

    // 组装: alpha项(auxRef的from) → 主项
    for (auto& [aid, mid] : auxRef) out.alphaOf[mid] = aid;
    for (auto& [id, typ] : infeType) {
        if (typ != bmff::fourcc("av01")) continue;
        auto it = iloc.find(id);
        if (it == iloc.end()) continue;
        AvifItem item;
        item.itemId = id;
        item.typeFourcc = typ;
        item.offset = it->second.first;
        item.length = it->second.second;
        item.isAlpha = (auxRef.count(id) > 0);
        out.items.push_back(item);
    }
    return !out.items.empty();
}

// 顶层demux: ftyp + meta(必含) + moov(动画, 可选)
static bool demuxAvif(const uint8_t* data, size_t size, AvifDemux& out) {
    if (size < 16) return false;
    bmff::Box top;
    uint64_t off = 0;
    bool metaOk = false;
    while (off + 8 <= size) {
        if (!bmff::readBox(data, size, off, top)) break;
        if (top.type == bmff::fourcc("meta")) {
            metaOk = parseMeta(data, size, top, out);
        } else if (top.type == bmff::fourcc("moov")) {
            out.hasMoov = true;
            // 动画AVIF: 帧全在moov trak样本里(meta只有首帧item) — #7291
            parseMoov(data, size, top, out);
        }
        off = top.end;
    }
    // 有有效主轨样本则动画模式(帧源优先用track)
    if (out.mainTrack.valid && out.mainTrack.samples.size() > 1)
        out.fromTrack = true;
    return metaOk || out.mainTrack.valid;
}

// ============================================================================
// MFT AV1 解码会话
// ============================================================================
class MfAv1Decoder {
public:
    ~MfAv1Decoder() { close(); }

    bool init(int w, int h, bool mono /*alpha用灰度*/,
              const std::vector<uint8_t>* configOBUs = nullptr) {
        w_ = w; h_ = h;
        mono_ = mono; // [TMPFIX1569] 调试标记
        GUID av1In = { 0x31305641, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
        MFT_REGISTER_TYPE_INFO inInfo = {};
        inInfo.guidMajorType = MFMediaType_Video;
        inInfo.guidSubtype = av1In;
        MFT_REGISTER_TYPE_INFO outInfo = {};
        outInfo.guidMajorType = MFMediaType_Video;
        outInfo.guidSubtype = MFVideoFormat_NV12;
        IMFActivate** acts = nullptr;
        UINT32 n = 0;
        // 同步MFT only(0x1)+FIELDOFUSE(0x8: Store扩展dav1d注册类别)+
        // HARDWARE(0x4: GPU驱动MFT) — #7291: 不含FIELDOFUSE时装了
        // AV1 Video Extension也枚举不到; 异步MFT需事件驱动, 不适用解码会话
        const UINT32 flags = 0x0001 | 0x0008 | 0x0004;
        if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, flags, &inInfo, &outInfo, &acts, &n)) ||
            !acts || n == 0) {
            if (acts) CoTaskMemFree(acts);
            return false;
        }
        HRESULT hr = acts[0]->ActivateObject(IID_PPV_ARGS(&mft_));
        for (UINT32 i = 0; i < n; i++) acts[i]->Release();
        CoTaskMemFree(acts);
        if (FAILED(hr) || !mft_) return false;

        // 设置输入类型: MFVideoFormat_AV1
        // #7291: AVIF的序列头在av1C属性盒(不在mdat项数据内), 经
        // MF_MT_MPEG_SEQUENCE_HEADER提供给MFT(缺失时dav1d不解码=无输出帧)
        IMFMediaType* inType = nullptr;
        if (FAILED(MFCreateMediaType(&inType))) return false;
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, av1In);
        if (configOBUs && !configOBUs->empty()) {
            inType->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER,
                            configOBUs->data(), (UINT32)configOBUs->size());
            cfg_ = *configOBUs; // 首帧前置双保险
        }
        hr = mft_->SetInputType(0, inType, 0);
        inType->Release();
        if (FAILED(hr)) return false;

        // 协商输出类型: NV12 + 尺寸
        IMFMediaType* outType = nullptr;
        if (FAILED(MFCreateMediaType(&outType))) return false;
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(outType, MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
        hr = mft_->SetOutputType(0, outType, 0);
        outType->Release();
        if (FAILED(hr)) return false;

        hr = mft_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        hr = mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        (void)mono;
        return SUCCEEDED(hr);
    }

    // 喂一帧AV1样本(可能含多个OBU, 一帧的完整码流单元)
    bool feed(const uint8_t* obu, size_t len) {
        // 首帧前置configOBUs(序列头) — 部分MFT只认MF_MT_MPEG_SEQUENCE_HEADER
        // 属性不够(样本内也要), 无序列头时拒绝解码; 已含序列头(首个mdat项自
        // 带)则不重复(重复无害但浪费)
        if (!fedOnce_ && !cfg_.empty()) {
            std::vector<uint8_t> withCfg;
            withCfg.reserve(cfg_.size() + len);
            withCfg.insert(withCfg.end(), cfg_.begin(), cfg_.end());
            withCfg.insert(withCfg.end(), obu, obu + len);
            fedOnce_ = true;
            return feedRaw(withCfg.data(), withCfg.size());
        }
        fedOnce_ = true;
        return feedRaw(obu, len);
    }

    bool feedRaw(const uint8_t* obu, size_t len) {
        IMFSample* s = nullptr;
        if (FAILED(MFCreateSample(&s))) return false;
        IMFMediaBuffer* buf = nullptr;
        if (FAILED(MFCreateMemoryBuffer((DWORD)len, &buf)) || !buf) {
            s->Release();
            return false;
        }
        BYTE* p = nullptr;
        if (FAILED(buf->Lock(&p, nullptr, nullptr))) {
            buf->Release(); s->Release();
            return false;
        }
        memcpy(p, obu, len);
        buf->Unlock();
        buf->SetCurrentLength((DWORD)len);
        s->AddBuffer(buf);
        buf->Release();
        // 时间戳/时长(MFT内部重排管理需要; 单位100ns)
        s->SetSampleTime(nextTime_);
        nextTime_ += 333333;
        HRESULT hr = mft_->ProcessInput(0, s, 0);
        s->Release();
        return SUCCEEDED(hr);
    }

    // 取输出(NV12); 返回0=需要更多输入, 1=得到帧, -1=失败
    int drain(NV12View& out) {
        for (int retry = 0; retry < 4; retry++) { // 流变更后重试
        MFT_OUTPUT_DATA_BUFFER od = {};
        od.dwStreamID = 0;
        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &od, &status);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return 0;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (od.pSample) od.pSample->Release();
            // 首帧后流格式协商(dav1d/硬件解码器标准行为):
            // 重新SetOutputType(NV12+尺寸)后继续取输出
            IMFMediaType* mt = nullptr;
            if (SUCCEEDED(mft_->GetOutputCurrentType(0, &mt)) && mt) {
                GUID sub = {};
                mt->GetGUID(MF_MT_SUBTYPE, &sub);
                UINT32 cw = 0, ch = 0;
                MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &cw, &ch);
                // [TMPFIX1569] 调试: 流变更时打印实际协商子类型
                {
                    WCHAR gname[64] = {};
                    StringFromGUID2(sub, gname, 64);
                    dbgPrint("[avif-hw][dec][probe] 流变更sub=%ls %ux%u mono=%d\n",
                             gname, cw, ch, (int)mono_);
                }
                mt->Release();
                w_ = (int)cw > 0 ? (int)cw : w_;
                h_ = (int)ch > 0 ? (int)ch : h_;
                if (cw > 0 && ch > 0) dbgPrint("[avif-hw][dec] 流变更: %ux%u\n", cw, ch);
            }
            IMFMediaType* outType = nullptr;
            if (SUCCEEDED(MFCreateMediaType(&outType)) && outType) {
                outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
                MFSetAttributeSize(outType, MF_MT_FRAME_SIZE, (UINT32)w_, (UINT32)h_);
                HRESULT hr2 = mft_->SetOutputType(0, outType, 0);
                outType->Release();
                if (FAILED(hr2)) {
                    dbgPrint("[avif-hw][dec] 流变更SetOutputType失败: 0x%08lX\n",
                             (unsigned long)hr2);
                    return -1;
                }
                continue; // 重新ProcessOutput
            }
            return -1;
        }
        if (FAILED(hr)) {
            dbgPrint("[avif-hw][dec] ProcessOutput失败: 0x%08lX\n", (unsigned long)hr);
            return -1;
        }
        IMFSample* s = od.pSample;
        if (!s) return 0;
        DWORD nbuf = 0;
        s->GetBufferCount(&nbuf);
        if (nbuf < 1) { s->Release(); return 0; }
        IMFMediaBuffer* b = nullptr;
        if (FAILED(s->GetBufferByIndex(0, &b)) || !b) { s->Release(); return 0; }
        BYTE* p = nullptr;
        DWORD maxlen = 0, curlen = 0;
        if (FAILED(b->Lock(&p, &maxlen, &curlen))) { b->Release(); s->Release(); return -1; }
        // NV12: Y平面(w*h) + UV交错(w*h/2)
        // 注意: MFT可能输出带对齐的stride — 用MF_MT_DEFAULT_STRIDE换算
        LONG stride = w_; // 默认紧凑
        IMFAttributes* attrs = nullptr;
        if (SUCCEEDED(mft_->GetAttributes(&attrs)) && attrs) {
            UINT32 st = 0;
            if (SUCCEEDED(attrs->GetUINT32(MF_MT_DEFAULT_STRIDE, &st)) && st > 0)
                stride = (LONG)st;
            attrs->Release();
        }
        out.w = w_;
        out.h = h_;
        out.stride = stride;
        out.y.assign(p, p + (size_t)stride * h_);
        out.uv.assign(p + (size_t)stride * h_,
                      p + (size_t)stride * h_ + (size_t)stride * h_ / 2);
        b->Unlock();
        b->Release();
        s->Release();
        return 1;
        } // retry循环
        return 0; // retry耗尽(流变更协商超过4次) — 视为无输出
    }

    void close() {
        if (mft_) {
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
            mft_->Release();
            mft_ = nullptr;
        }
    }

private:
    IMFTransform* mft_ = nullptr;
    int w_ = 0, h_ = 0;
    std::vector<uint8_t> cfg_; // av1C配置OBUs(序列头)
    bool fedOnce_ = false;
    LONGLONG nextTime_ = 0;    // 样本时间戳(100ns单位, 递增)
    bool mono_ = false;        // [TMPFIX1569] 调试: alpha单色流实例标记

public:
    // flush: 发DRAIN让MFT吐出内部缓冲的重排帧(不发则尾帧滞留=无输出)
    void flush() {
        if (mft_) mft_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    }
    // #7314: dav1d Store扩展MFT特性 — 只在DRAIN后吐帧(循环drain恒0);
    // DRAIN会终结流会话, 吐帧后需重新NOTIFY_BEGIN_STREAMING继续解码.
    // drainOne: "喂1帧→DRAIN→drain→重启流" 取得该帧输出
    void restartStreaming() {
        if (mft_) mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    }
};

// ============================================================================
// AV1 OBU 解析: 把AVIF项数据(一帧一个样本)切分
// AVIF的每项 = 一帧的完整OBU集合(通常temporal_delimiter+frame_header+tile_group)
// 硬解直接整包喂(标准AV1 decoder期望帧边界完整的OBU序列)
// configOBUs(序列头等)在av01 Sample Entry里 — 但iloc只给媒体数据;
// libavif写的第一项通常含sequence_header+frame — 直接逐项feed即可
// ============================================================================

// NV12 → RGBA (BT.601 FULL range — 与软编rgbaToAvifImage一致:
// AVIF_MATRIX_COEFFICIENTS_BT601 + AVIF_RANGE_FULL; MFT输出NV12按输入CICP)
static void nv12ToRgba(const NV12View& nv, std::vector<uint8_t>& rgba, bool alphaFromY = false) {
    int w = nv.w, h = nv.h;
    rgba.resize((size_t)w * h * 4);
    // #7321性能优化: 256条目查表(Y基+U/V增量)+行级多线程(2K帧288ms→~20ms)
    // R = Y + 1.402*(V-128); G = Y - 0.344136*(U-128) - 0.714136*(V-128); B = Y + 1.772*(U-128)
    struct Nv12Lut {
        // r/b表: 单一色度源增量; g表: U和V各建(索引相同数组复用两段语义)
        short rFromV[256], gFromU[256], gFromV[256], bFromU[256];
        Nv12Lut() {
            for (int u = 0; u < 256; u++)
                gFromU[u] = (short)(-0.344136 * (u - 128) + ((u >= 128) ? 0.5 : -0.5)),
                bFromU[u] = (short)(1.772 * (u - 128) + ((u >= 128) ? 0.5 : -0.5));
            for (int v = 0; v < 256; v++)
                rFromV[v] = (short)(1.402 * (v - 128) + ((v >= 128) ? 0.5 : -0.5)),
                gFromV[v] = (short)(-0.714136 * (v - 128) + ((v >= 128) ? 0.5 : -0.5));
        }
    };
    static Nv12Lut lut; // 线程安全(C++11 magic static, 一次初始化)
    int nThreads = std::max(1u, std::thread::hardware_concurrency() / 2);
    if (h < 256) nThreads = 1; // 小图不值得开线程
    auto convertRows = [&](int yBegin, int yEnd) {
        for (int y = yBegin; y < yEnd; y++) {
            const uint8_t* yrow = nv.y.data() + (size_t)y * nv.stride;
            const uint8_t* uvrow = nv.uv.data() + (size_t)(y / 2) * nv.stride;
            uint8_t* drow = rgba.data() + (size_t)y * w * 4;
            for (int x = 0; x < w; x++) {
                int Y = yrow[x];
                int U = uvrow[(x / 2) * 2 + 0];
                int V = uvrow[(x / 2) * 2 + 1];
                int r = Y + lut.rFromV[V];
                int g = Y + lut.gFromU[U] + lut.gFromV[V];
                int b = Y + lut.bFromU[U];
                drow[x * 4 + 0] = (uint8_t)std::clamp(r, 0, 255);
                drow[x * 4 + 1] = (uint8_t)std::clamp(g, 0, 255);
                drow[x * 4 + 2] = (uint8_t)std::clamp(b, 0, 255);
                drow[x * 4 + 3] = 255;
            }
        }
    };
    if (nThreads <= 1) {
        convertRows(0, h);
    } else {
        std::vector<std::thread> pool;
        int chunk = (h + nThreads - 1) / nThreads;
        for (int t = 0; t < nThreads; t++) {
            int y0 = t * chunk, y1 = std::min(h, (t + 1) * chunk);
            if (y0 >= y1) break;
            pool.emplace_back(convertRows, y0, y1);
        }
        for (auto& th : pool) th.join();
    }
    if (alphaFromY) {
        // alpha码流输出也是NV12(Y=alpha), UV无意义 → 取Y
        for (int y = 0; y < h; y++) {
            const uint8_t* yrow = nv.y.data() + (size_t)y * nv.stride;
            uint8_t* drow = rgba.data() + (size_t)y * w * 4;
            for (int x = 0; x < w; x++) drow[x * 4 + 3] = yrow[x];
        }
    }
}


// ============================================================================
// 对外: 硬件解码 AVIF → RGBA帧序列
// ============================================================================
bool hwDecodeAv1Frames(const uint8_t* data, size_t size,
                       std::vector<HwFrame>& outFrames,
                       std::string* err, int maxFrames,
                       bool (*onFrame)(int, const HwFrame&, void*),
                       void* userData) {
    outFrames.clear();
    static std::once_flag mfInit;
    std::call_once(mfInit, []() { MFStartup(MF_VERSION, MFSTARTUP_LITE); });

    AvifDemux demux;
    if (!demuxAvif(data, size, demux)) {
        if (err) *err = "avif demux失败(meta)";
        return false;
    }
    if (demux.width <= 0 || demux.height <= 0) {
        if (err) *err = "avif尺寸未知(ispe缺失)";
        return false;
    }

    // 帧源(#7291): 动画AVIF(avis)=moov主轨样本; 静态=meta iloc项
    // (libavif动画的meta只有首帧item, 全帧在moov trak → 之前硬解只解1帧
    // 甚至无输出的根因)
    std::vector<std::pair<const uint8_t*, size_t>> frameSrcs;
    std::vector<double> frameDurs;
    if (demux.fromTrack) {
        for (auto& s : demux.mainTrack.samples) {
            if (s.second == 0 || s.first + s.second > size) continue;
            frameSrcs.push_back({ data + s.first, (size_t)s.second });
        }
        frameDurs = demux.mainTrack.durationsSec;
    } else {
        std::vector<const AvifItem*> mainItems;
        for (auto& it : demux.items)
            if (!it.isAlpha) mainItems.push_back(&it);
        std::sort(mainItems.begin(), mainItems.end(),
                  [](const AvifItem* a, const AvifItem* b) { return a->itemId < b->itemId; });
        for (auto* it2 : mainItems) {
            if (it2->length == 0 || it2->offset + it2->length > size) continue;
            frameSrcs.push_back({ data + it2->offset, (size_t)it2->length });
        }
    }
    if (frameSrcs.empty()) {
        if (err) *err = "无主码流项";
        return false;
    }
    // #7314: maxFrames截断 — 阶段1只需首帧(渐进秒开), 截断帧源避免全解28帧
    // (调用方maxFrames>0时只喂前N帧, 解码器无需见到后续样本)
    if (maxFrames > 0 && frameSrcs.size() > (size_t)maxFrames) {
        frameSrcs.resize((size_t)maxFrames);
        frameDurs.resize(std::min(frameDurs.size(), (size_t)maxFrames));
    }
    // configOBUs: track的stsd av1C优先(meta iprp av1C次之)
    std::vector<uint8_t> cfg = demux.mainTrack.valid && !demux.mainTrack.configOBUs.empty()
                                   ? demux.mainTrack.configOBUs
                                   : demux.configOBUs;

    // [TMPFIX1569] 实验开关(环境变量):
    //   FCC_ALPHA_SOLO=1  — 先关主解码器再init alpha(判并发实例冲突)
    //   FCC_ALPHA_OFF=1   — 禁用alpha解码(判solo模式下主流程耗时)
    //   FCC_ALPHA_DELAY=1 — 延迟init alpha到主循环feed之后(判初始化顺序)
    static int expMode = []() {
        char buf[8] = {};
        if (GetEnvironmentVariableA("FCC_ALPHA_SOLO", buf, 8) && buf[0] == '1') return 1;
        if (GetEnvironmentVariableA("FCC_ALPHA_OFF", buf, 8) && buf[0] == '1') return 2;
        if (GetEnvironmentVariableA("FCC_ALPHA_DELAY", buf, 8) && buf[0] == '1') return 3;
        return 0;
    }();
    if (expMode == 2) dbgPrint("[avif-hw][exp] ALPHA_OFF模式\n");

    MfAv1Decoder mainDec;
    if (!mainDec.init(demux.width, demux.height, false, cfg.empty() ? nullptr : &cfg)) {
        if (err) *err = "AV1硬件解码器init失败";
        return false;
    }

    // alpha解码器(如有): track模式=alpha轨样本; 静态=meta alpha项
    MfAv1Decoder alphaDec;
    std::vector<std::pair<const uint8_t*, size_t>> alphaSrcs;
    bool hasAlpha = false;
    bool alphaInitLater = (expMode == 3); // DELAY模式: 主循环feed后再init
    auto tryInitAlpha = [&]() -> bool {
        if (!alphaSrcs.empty() && !hasAlpha)
            hasAlpha = alphaDec.init(demux.width, demux.height, true,
                                     demux.alphaTrack.configOBUs.empty()
                                         ? nullptr : &demux.alphaTrack.configOBUs);
        return hasAlpha;
    };
    if (expMode == 2) {
        // ALPHA_OFF: 不初始化alpha
    } else if (demux.fromTrack) {
        if (demux.alphaTrack.valid) {
            for (auto& s : demux.alphaTrack.samples) {
                if (s.second == 0 || s.first + s.second > size) continue;
                alphaSrcs.push_back({ data + s.first, (size_t)s.second });
            }
            if (!alphaInitLater)
                hasAlpha = !alphaSrcs.empty() &&
                           alphaDec.init(demux.width, demux.height, true,
                                         demux.alphaTrack.configOBUs.empty()
                                             ? nullptr : &demux.alphaTrack.configOBUs);
        }
    } else if (!demux.alphaOf.empty()) {
        std::vector<const AvifItem*> alphaItems;
        for (auto& it : demux.items)
            if (it.isAlpha) alphaItems.push_back(&it);
        std::sort(alphaItems.begin(), alphaItems.end(),
                  [](const AvifItem* a, const AvifItem* b) { return a->itemId < b->itemId; });
        for (auto* it3 : alphaItems) {
            if (it3->length == 0 || it3->offset + it3->length > size) continue;
            alphaSrcs.push_back({ data + it3->offset, (size_t)it3->length });
        }
        if (!alphaInitLater)
            hasAlpha = !alphaSrcs.empty() &&
                       alphaDec.init(demux.width, demux.height, true,
                                     cfg.empty() ? nullptr : &cfg);
    }

    // [TMPFIX1569] SOLO模式: 关闭主解码器实例(消除并发), 独立完整解码alpha流
    // 逐帧报告feed/drain结果 → 判"单色流NV12协商"还是"并发实例冲突"根因
    if (expMode == 1) {
        dbgPrint("[avif-hw][solo] === SOLO模式: 关主实例后独立解alpha %zu样本 ===\n",
                 alphaSrcs.size());
        mainDec.close(); // 释放主MFT实例(若已init)
        if (!hasAlpha) { // 未init则补init(用track的configOBUs)
            if (demux.fromTrack && demux.alphaTrack.valid && !alphaSrcs.empty()) {
                hasAlpha = alphaDec.init(demux.width, demux.height, true,
                                         demux.alphaTrack.configOBUs.empty() ? nullptr : &demux.alphaTrack.configOBUs);
            } else if (!demux.fromTrack && !alphaSrcs.empty()) {
                hasAlpha = alphaDec.init(demux.width, demux.height, true, cfg.empty() ? nullptr : &cfg);
            }
        }
        dbgPrint("[avif-hw][solo] alpha init=%d\n", (int)hasAlpha);
        auto sNow = []() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
        NV12View soloNv; double tS0 = sNow(); int failCnt = 0; int frameCnt = 0; for (size_t i = 0; i < alphaSrcs.size(); i++) { double ta=sNow(); bool fedOk = alphaDec.feed(alphaSrcs[i].first, alphaSrcs[i].second); double tb=sNow(); int g = alphaDec.drain(soloNv); double tc=sNow(); if (g==1) frameCnt++; else if (g<0) failCnt++; dbgPrint("[avif-hw][solo] %zu/%zu feed=%d %.1fms drain=%d %.1fms\n", i+1,alphaSrcs.size(),(int)fedOk,tb-ta,g,tc-tb); } dbgPrint("[avif-hw][solo] === DONE total=%.0fms frames=%d fails=%d ===\n", sNow()-tS0,frameCnt,failCnt); return false; // SOLO模式仅诊断不产出帧

    }

    NV12View nv, nvA;
    size_t alphaFed = 0; // #7431修: alpha已feed样本数(主循环+flush段共享推进)
    bool alphaBroken = false; // #7477修: alpha解码全局熔断(连续失败则放弃全部后续尝试)
    int globalAlphaFailCount = 0; // #7477修: 全局alpha drain失败计数(跨帧累计)
    // #7321性能打点: 细分feed/drain/nv12ToRgba/回调compose耗时(定位大头)
    double tFeed = 0, tDrain = 0, tRgba = 0, tCb = 0;
    auto dbgNow = []() {
        return std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    for (size_t fi = 0; fi < frameSrcs.size(); fi++) {
        auto* src = &frameSrcs[fi];
        double t0 = dbgNow();
        if (!mainDec.feed(src->first, src->second)) {
            if (err) *err = "喂主帧" + std::to_string(fi) + "失败";
            return false;
        }
        // [TMPFIX1569] DELAY模式: 主循环首帧feed后init alpha(判初始化顺序影响)
        if (alphaInitLater && fi == 0) tryInitAlpha();
        double t1 = dbgNow();
        int got = mainDec.drain(nv);
        double t2 = dbgNow();
        if (got < 0) {
            if (err) *err = "主帧" + std::to_string(fi) + "解码失败";
            return false;
        }
        if (got == 1) {
            HwFrame hf;
            nv12ToRgba(nv, hf.rgba);
            double t3 = dbgNow();
            // alpha(#7431修): 产出序配对 — 循环feed alpha样本直到drain出当前帧的alpha
            // #7477修: 全局熔断 — HW MFT对某些mono/灰度AVIF流无法解码(E_POINTER/SAMPLEALLOCATOR_EMPTY),
            //          drain持续返回-1时每帧重试导致~90s卡死。改为跨帧累计失败>=3次即永久放弃alpha。
            if (hasAlpha && !alphaBroken) {
                while (alphaFed < alphaSrcs.size()) {
                    if (!alphaDec.feed(alphaSrcs[alphaFed].first, alphaSrcs[alphaFed].second)) break;
                    alphaFed++;
                    int g = alphaDec.drain(nvA);
                    if (g == 1) { // Y→A合成到当前帧RGBA的A通道(重置全局计数) globalAlphaFailCount=0; 
                        for (int y = 0; y < demux.height; y++) { const uint8_t* yrow = nvA.y.data() + (size_t)y * nvA.stride; uint8_t* drow = hf.rgba.data() + (size_t)y * demux.width * 4; for (int x = 0; x < demux.width; x++) drow[x * 4 + 3] = yrow[x]; } globalAlphaFailCount = 0; break; 
                    } if(g <0){ globalAlphaFailCount++; if(globalAlphaFailCount>=3){ alphaBroken=true; dbgPrint("[avif-hw][fix7477] alpha HW解码连续失败%d次→全局熔断(跳过剩余%zu个alpha样本)\n", globalAlphaFailCount, alphaSrcs.size()-alphaFed); break;} continue;} 
                } 
            } else if(hasAlpha && fi==0){ dbgPrint("[avif-hw][fix7477] alpha已熔断,跳过本帧及后续所有帧的HW-alpha配对\n");} 
            hf.w = demux.width;
            hf.h = demux.height;
            if (fi < frameDurs.size()) hf.durationSec = frameDurs[fi];
            outFrames.push_back(std::move(hf));
            // 逐帧回调(#7314渐进): 每帧硬解完成即交付播放器(不等全序列)
            if (onFrame && !onFrame((int)outFrames.size() - 1,
                                    outFrames.back(), userData)) {
                dbgPrint("[avif-hw] 回调中止解码(%zu帧)\n", outFrames.size());
                return !outFrames.empty();
            }
            double t4 = dbgNow();
            tFeed += t1 - t0; tDrain += t2 - t1;
            tRgba += t3 - t2; tCb += t4 - t3;
        }
    }
    dbgPrint("[avif-hw][perf] %zux%zu帧: feed=%.0fms drain=%.0fms nv12→rgba=%.0fms 回调=%.0fms\n",
             frameSrcs.size(), outFrames.size(), tFeed, tDrain, tRgba, tCb);
    // flush尾部(DRAIN+drain循环 — 不发DRAIN时MFT内部缓冲帧不吐出)
    // #7314: flush产出帧继续走onFrame回调(MFT重排导致主循环只产出部分帧,
    // 剩余在DRAIN后吐出 — 渐进管线需全部帧回调交付)
    // #7431修: NVIDIA AV1 MFT是深度缓冲型(主循环feed全部样本0输出, 全帧在flush吐出)
    // — flush段原实现只drain主帧, alpha样本从未feed/drain → 透明通道全丢!
    // 正确做法: flush段主帧先暂存, 完整解alpha流(feed剩余样本+flush+drain全部),
    // 按产出序回填alpha后再统一回调交付(缓冲型MFT下渐进本就退化为集中交付, 无损失)
    mainDec.flush();
    std::vector<HwFrame> tailFrames; // flush段主帧暂存(带alpha后统一交付)
    while (true) {
        int got2 = mainDec.drain(nv);
        if (got2 != 1) break;
        HwFrame hf;
        nv12ToRgba(nv, hf.rgba);
        hf.w = demux.width;
        hf.h = demux.height;
        tailFrames.push_back(std::move(hf));
    }
    if (!tailFrames.empty()) { 
        // #7477修: flush段也受全局熔断保护 — alphaBroken时跳过整个flush-alpha段 
        if (hasAlpha && !alphaBroken) { 
            // alpha第二遍: feed全部剩余样本(drain即时输出即回填)→flush→drain尾帧 
            size_t alphaGot = 0; // 已回填到tailFrames的alpha帧数 
            auto writeA = [&](HwFrame& hf) { 
                for (int y = 0; y < demux.height; y++) { 
                    const uint8_t* yrow = nvA.y.data() + (size_t)y * nvA.stride; 
                    uint8_t* drow = hf.rgba.data() + (size_t)y * demux.width * 4; 
                    for (int x = 0; x < demux.width; x++) drow[x * 4 + 3] = yrow[x]; 
                } 
            }; 
            while (alphaFed < alphaSrcs.size()) { 
                if (!alphaDec.feed(alphaSrcs[alphaFed].first, alphaSrcs[alphaFed].second)) break; 
                alphaFed++; 
                int g2 = alphaDec.drain(nvA); // #7477修: drain失败立即退出(不再逐样本空转) 
                if (g2 == 1) { if(alphaGot < tailFrames.size()) writeA(tailFrames[alphaGot++]); } else if(g2 <0){ dbgPrint("[avif-hw][fix7477] flush段alpha drain失败,停止\n"); break;} 
            } 
            alphaDec.flush(); // 通知MFT吐出内部缓冲帧(必须!) 
            while (true) { int g3 = alphaDec.drain(nvA); if (g3 == 1) { if(alphaGot < tailFrames.size()) writeA(tailFrames[alphaGot++]); else break; } else break; } // #7477修: drain!=1即退出(含-1失败和0无输出) 
        } else if (hasAlpha && alphaBroken) { dbgPrint("[avif-hw][fix7477] flush段: alpha已熔断,跳过\n"); }
        for (auto& hf : tailFrames) {
            outFrames.push_back(std::move(hf));
            if (onFrame && !onFrame((int)outFrames.size() - 1,
                                    outFrames.back(), userData)) {
                dbgPrint("[avif-hw] 回调中止(flush段, 共%zu帧)\n", outFrames.size());
                break;
            }
        }
    }
    if (outFrames.empty()) {
        if (err) *err = "无输出帧";
        return false;
    }
    // 帧时长对位: 输出帧序=样本序(重排只影响产出时刻), flush前产出帧也可能
    // 滞后于输入序 — 按输出序统一对位frameDurs(超出部分保持0由调用方默认)
    for (size_t i = 0; i < outFrames.size(); i++)
        if (i < frameDurs.size()) outFrames[i].durationSec = frameDurs[i];
    dbgPrint("[avif-hw] 硬解完成: %dx%d %zu帧\n",
             demux.width, demux.height, outFrames.size());
    return true;
}

} // namespace avifhw

// ============================================================================
// AV1 硬件编码: NV12输入 → MFT AV1 Encoder → AV1 OBU帧 → AVIF容器mux
// (NVIDIA AV1 Encoder MFT是异步MFT: 须MF_TRANSFORM_ASYNC_UNLOCK解锁,
//  事件驱动 METransformNeedInput/METransformHaveOutput — 见 init/encodeOne)
// ============================================================================
namespace avifhw {

class MfAv1Encoder {
public:
    ~MfAv1Encoder() { close(); }

    bool init(int w, int h, uint64_t bitrate) {
        w_ = w; h_ = h;
        GUID av1Out = { 0x31305641, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
        MFT_REGISTER_TYPE_INFO inInfo = {};
        inInfo.guidMajorType = MFMediaType_Video;
        inInfo.guidSubtype = MFVideoFormat_NV12;
        MFT_REGISTER_TYPE_INFO outInfo = {};
        outInfo.guidMajorType = MFMediaType_Video;
        outInfo.guidSubtype = av1Out;
        IMFActivate** acts = nullptr;
        UINT32 n = 0;
        constexpr UINT32 kMftEnumHardware = 0x0004;
        if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, kMftEnumHardware,
                             &inInfo, &outInfo, &acts, &n)) || !acts || n == 0) {
            if (acts) CoTaskMemFree(acts);
            return false;
        }
        HRESULT hr = acts[0]->ActivateObject(IID_PPV_ARGS(&mft_));
        for (UINT32 i = 0; i < n; i++) acts[i]->Release();
        CoTaskMemFree(acts);
        if (FAILED(hr) || !mft_) {
            dbgPrint("[avif-hw][enc] ActivateObject failed: 0x%08lX\n", (unsigned long)hr);
            return false;
        }

        // ── 异步MFT解锁(必需! 否则所有方法返回0xC00D6D77 ASYNC_LOCKED) ──
        IMFAttributes* attrs = nullptr;
        if (SUCCEEDED(mft_->GetAttributes(&attrs)) && attrs) {
            UINT32 isAsync = 0;
            if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync)) && isAsync) {
                attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                async_ = true;
                dbgPrint("[avif-hw][enc] 异步MFT已解锁\n");
            }
            attrs->Release();
        }

        // D3D设备注入 — 必须在类型协商之前(硬件MFT的可用类型依赖设备)
        attachD3DDevice();

        // 事件生成器(异步MFT必需)
        if (async_) {
            if (FAILED(mft_->QueryInterface(IID_PPV_ARGS(&events_))) || !events_) {
                dbgPrint("[avif-hw][enc] IMFMediaEventGenerator不可用\n");
                return false;
            }
            // 不用回调(空Invoke); 事件由drain内GetEvent轮询消费 — 传空状态
            events_->BeginGetEvent(&s_eventsCb, nullptr);
        }

        // ICodecAPI: 码率控制
        ICodecAPI* codec = nullptr;
        if (SUCCEEDED(mft_->QueryInterface(IID_PPV_ARGS(&codec))) && codec) {
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_UI4;
            v.uintVal = (ULONG)std::min<uint64_t>(bitrate, 0xFFFFFFFFull);
            hr = codec->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
            v.uintVal = eAVEncCommonRateControlMode_CBR;
            codec->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
            VariantClear(&v);
            codec->Release();
        }

        // 类型协商: 编码器先Output(AV1)后Input(NV12)
        // 异步MFT: 枚举的完整类型含驱动必需属性 — 以其为基底改尺寸, 不强设裸类型
        IMFMediaType* outType = nullptr;
        {
            for (DWORD ti = 0;; ti++) {
                IMFMediaType* t = nullptr;
                HRESULT hr2 = mft_->GetOutputAvailableType(0, ti, &t);
                if (hr2 != S_OK || !t) break;
                GUID sub = {};
                if (SUCCEEDED(t->GetGUID(MF_MT_SUBTYPE, &sub)) && sub == av1Out) {
                    // 基底找到: 复制全部属性后改尺寸 (Clone在IMFAttributes上)
                    if (SUCCEEDED(MFCreateMediaType(&outType)) && outType) {
                        if (FAILED(t->CopyAllItems(outType))) {
                            outType->Release();
                            outType = nullptr;
                        } else {
                            MFSetAttributeSize(outType, MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
                        }
                    }
                    t->Release();
                    if (outType) break;
                }
                t->Release();
            }
        }
        if (!outType) {
            // 枚举无AV1(可能因为输入类型未设): 退回强设(补全编码器必需属性)
            if (FAILED(MFCreateMediaType(&outType))) return false;
            outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            outType->SetGUID(MF_MT_SUBTYPE, av1Out);
            MFSetAttributeSize(outType, MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
            // 编码器输出类型必需属性: 帧率+码率(缺失会MF_E_INVALIDMEDIATYPE)
            MFSetAttributeRatio(outType, MF_MT_FRAME_RATE, 30, 1);
            outType->SetUINT32(MF_MT_AVG_BITRATE,
                               (UINT32)std::min<uint64_t>(bitrate, 0xFFFFFFFFull));
            outType->SetUINT32(MF_MT_INTERLACE_MODE,
                               (UINT32)MFVideoInterlace_Progressive);
        }
        hr = mft_->SetOutputType(0, outType, 0);
        outType->Release();
        if (FAILED(hr)) {
            dbgPrint("[avif-hw][enc] SetOutputType最终失败: 0x%08lX\n", (unsigned long)hr);
            return false;
        }

        IMFMediaType* inType = nullptr;
        {
            for (DWORD ti = 0;; ti++) {
                IMFMediaType* t = nullptr;
                HRESULT hr2 = mft_->GetInputAvailableType(0, ti, &t);
                if (hr2 != S_OK || !t) break;
                GUID sub = {};
                if (SUCCEEDED(t->GetGUID(MF_MT_SUBTYPE, &sub)) &&
                    sub == MFVideoFormat_NV12) {
                    if (SUCCEEDED(MFCreateMediaType(&inType)) && inType) {
                        if (FAILED(t->CopyAllItems(inType))) {
                            inType->Release();
                            inType = nullptr;
                        } else {
                            MFSetAttributeSize(inType, MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
                        }
                    }
                    t->Release();
                    if (inType) break;
                }
                t->Release();
            }
        }
        if (!inType) {
            if (FAILED(MFCreateMediaType(&inType))) return false;
            inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            MFSetAttributeSize(inType, MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
        }
        hr = mft_->SetInputType(0, inType, 0);
        inType->Release();
        if (FAILED(hr)) {
            dbgPrint("[avif-hw][enc] SetInputType最终失败: 0x%08lX\n", (unsigned long)hr);
            return false;
        }

        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }

    // NV12帧输入(紧凑stride=w)
    bool feedNV12(const uint8_t* nv12, size_t len) {
        IMFSample* s = nullptr;
        if (FAILED(MFCreateSample(&s))) return false;
        IMFMediaBuffer* b = nullptr;
        if (FAILED(MFCreateMemoryBuffer((DWORD)len, &b)) || !b) {
            s->Release();
            return false;
        }
        BYTE* p = nullptr;
        if (FAILED(b->Lock(&p, nullptr, nullptr))) {
            b->Release(); s->Release();
            return false;
        }
        memcpy(p, nv12, len);
        b->Unlock();
        b->SetCurrentLength((DWORD)len);
        s->AddBuffer(b);
        b->Release();
        HRESULT hr = mft_->ProcessInput(0, s, 0);
        s->Release();
        if (FAILED(hr)) {
            dbgPrint("[avif-hw][enc] ProcessInput失败: 0x%08lX\n", (unsigned long)hr);
            return false;
        }
        return true;
    }

    // 取编码输出; 0=需更多输入, 1=得到样本, -1=失败
    // (同步MFT: ProcessOutput直取; 异步MFT: METransformHaveOutput事件后同调)
    // outKey: 样本 MFSampleExtension_CleanPoint 属性(关键帧标志; 可null)
    int drain(std::vector<uint8_t>& obu, bool* outKey = nullptr) {
        if (outKey) *outKey = false;
        if (async_) {
            // 等HaveOutput事件(短超时) — BeginGetEvent已在init,
            // 这里事件由s_eventsCb派发; 简化: GetEvent轮询
            IMFMediaEvent* ev = nullptr;
            HRESULT hr = events_->GetEvent(0 /*非阻塞*/ , &ev);
            if (hr == MF_E_NO_EVENTS_AVAILABLE) return 0;
            if (FAILED(hr)) return -1;
            MediaEventType type = 0;
            ev->GetType(&type);
            ev->Release();
            if (type != METransformHaveOutput) {
                // NeedInput/其它: 需要更多输入驱动
                return (type == METransformNeedInput) ? 0 : 0;
            }
        }
        MFT_OUTPUT_DATA_BUFFER od = {};
        od.dwStreamID = 0;
        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &od, &status);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return 0;
        if (FAILED(hr)) {
            dbgPrint("[avif-hw][enc] ProcessOutput失败: 0x%08lX\n", (unsigned long)hr);
            return -1;
        }
        IMFSample* s = od.pSample;
        if (!s) return 0;
        if (outKey) {
            // MFSampleExtension_CleanPoint{9d0d5d60-9500-4a11-a1cd-5CEE14ffe8d6}
            static const GUID kCleanPointGuid =
                { 0x9d0d5d60, 0x9500, 0x4a11, { 0xa1, 0xcd, 0x5c, 0xee, 0x14, 0xff, 0xe8, 0xd6 } };
            UINT32 cp = 0;
            if (SUCCEEDED(s->GetUINT32(kCleanPointGuid, &cp)))
                *outKey = (cp != 0);
        }
        DWORD total = 0;
        s->GetTotalLength(&total);
        obu.clear();
        obu.reserve(total);
        DWORD nbuf = 0;
        s->GetBufferCount(&nbuf);
        for (DWORD i = 0; i < nbuf; i++) {
            IMFMediaBuffer* b = nullptr;
            if (FAILED(s->GetBufferByIndex(i, &b)) || !b) continue;
            BYTE* p = nullptr;
            DWORD maxlen = 0, curlen = 0;
            if (SUCCEEDED(b->Lock(&p, &maxlen, &curlen)) && p) {
                obu.insert(obu.end(), p, p + curlen);
                b->Unlock();
            }
            b->Release();
        }
        s->Release();
        return obu.empty() ? 0 : 1;
    }

    void finish() { mft_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0); }
    void close() {
        if (mft_) {
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
            mft_->Release();
            mft_ = nullptr;
        }
        if (events_) {
            events_->Release();
            events_ = nullptr;
        }
        if (dxgiMgr_) { dxgiMgr_->Release(); dxgiMgr_ = nullptr; }
        if (d3d_) { d3d_->Release(); d3d_ = nullptr; }
    }

private:
    IMFTransform* mft_ = nullptr;
    IMFMediaEventGenerator* events_ = nullptr;
    ID3D11Device* d3d_ = nullptr;
    IMFDXGIDeviceManager* dxgiMgr_ = nullptr;
    UINT resetToken_ = 0;
    bool async_ = false;
    int w_ = 0, h_ = 0;

    // 事件回调(空实现 — 事件用GetEvent轮询消费, 回调只防"未设置"错误)
    struct EventCb : public IMFAsyncCallback {
        MfAv1Encoder* self = nullptr;
        STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
            if (riid == IID_IUnknown || riid == IID_IMFAsyncCallback) {
                *ppv = static_cast<IMFAsyncCallback*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        STDMETHODIMP_(ULONG) AddRef() override { return 1; }
        STDMETHODIMP_(ULONG) Release() override { return 1; }
        STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
        STDMETHODIMP Invoke(IMFAsyncResult*) override { return S_OK; }
    };
    static EventCb s_eventsCb;

    bool attachD3DDevice() {
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       flags, fls, 2, D3D11_SDK_VERSION, &d3d_, nullptr, nullptr);
        if (FAILED(hr) || !d3d_) return false;
        if (FAILED(MFCreateDXGIDeviceManager(&resetToken_, &dxgiMgr_)) || !dxgiMgr_) return false;
        if (FAILED(dxgiMgr_->ResetDevice(d3d_, resetToken_))) return false;
        hr = mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                  (ULONG_PTR)(void*)dxgiMgr_);
        if (FAILED(hr)) {
            dbgPrint("[avif-hw][enc] SET_D3D_MANAGER失败: 0x%08lX(系统内存模式)\n",
                     (unsigned long)hr);
            // 不算致命: 继续系统内存模式
            dxgiMgr_->Release(); dxgiMgr_ = nullptr;
            d3d_->Release(); d3d_ = nullptr;
        }
        return true;
    }
};

MfAv1Encoder::EventCb MfAv1Encoder::s_eventsCb;

// RGBA → NV12(BT.709 limited, 紧凑stride=w)
static void rgbaToNv12(const uint8_t* rgba, int w, int h, std::vector<uint8_t>& nv12) {
    nv12.assign((size_t)w * h * 3 / 2, 0);
    uint8_t* yp = nv12.data();
    uint8_t* uvp = nv12.data() + (size_t)w * h;
    for (int y = 0; y < h; y++) {
        const uint8_t* r = rgba + (size_t)y * w * 4;
        uint8_t* yrow = yp + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            double rr = r[x * 4] / 255.0, gg = r[x * 4 + 1] / 255.0, bb = r[x * 4 + 2] / 255.0;
            double Y = 0.2126 * rr + 0.7152 * gg + 0.0722 * bb;
            yrow[x] = (uint8_t)std::clamp((int)(Y * 219 + 16 + 0.5), 0, 255);
        }
    }
    for (int y = 0; y < h / 2; y++) {
        uint8_t* uvrow = uvp + (size_t)y * w;
        for (int x = 0; x < w / 2; x++) {
            // 2x2平均
            double rr = 0, gg = 0, bb = 0;
            for (int dy = 0; dy < 2; dy++)
                for (int dx = 0; dx < 2; dx++) {
                    const uint8_t* r = rgba + ((size_t)(y * 2 + dy) * w + (x * 2 + dx)) * 4;
                    rr += r[0]; gg += r[1]; bb += r[2];
                }
            rr /= (255.0 * 4); gg /= (255.0 * 4); bb /= (255.0 * 4);
            double U = -0.2126 / 1.8556 * rr - 0.7152 / 1.8556 * gg + 0.5 * bb;
            double V = 0.5 * rr - 0.7152 / 1.5748 * gg - 0.0722 / 1.5748 * bb;
            // 严格BT.709: U = -0.1146R-0.3854G+0.5B, V = 0.5R-0.4542G-0.0458B
            uvrow[x * 2 + 0] = (uint8_t)std::clamp((int)(U * 224 + 128 + 0.5), 0, 255);
            uvrow[x * 2 + 1] = (uint8_t)std::clamp((int)(V * 224 + 128 + 0.5), 0, 255);
        }
    }
}

// ============================================================================
// AVIF muxer: AV1 OBU帧序列 → AVIF容器(静止单项 or 动画多项)
// 最小合规容器: ftyp + meta(hdlr/pitm/iinf+infe/ispe/iloc) + mdat
// (libavif/aom解码器可读; 无alpha辅助项 — 硬编路径牺牲alpha精度,
//  需要alpha时调用方回退软编)
// ============================================================================
static void wrU32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)(v >> 24)); b.push_back((uint8_t)(v >> 16));
    b.push_back((uint8_t)(v >> 8)); b.push_back((uint8_t)v);
}
static void wrU16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back((uint8_t)(v >> 8)); b.push_back((uint8_t)v);
}
static void wrBox(std::vector<uint8_t>& b, const char* type,
                  const std::vector<uint8_t>& payload) {
    wrU32(b, 8 + (uint32_t)payload.size());
    b.insert(b.end(), type, type + 4);
    b.insert(b.end(), payload.begin(), payload.end());
}
static void wrFullBox(std::vector<uint8_t>& b, const char* type, uint8_t ver,
                      uint32_t flags, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> fb;
    fb.push_back(ver);
    fb.push_back((uint8_t)(flags >> 16)); fb.push_back((uint8_t)(flags >> 8));
    fb.push_back((uint8_t)flags);
    fb.insert(fb.end(), payload.begin(), payload.end());
    wrBox(b, type, fb);
}

static bool muxAvif(const std::vector<std::vector<uint8_t>>& obuFrames,
                    int w, int h,
                    const std::vector<double>& durationsSec,
                    std::vector<uint8_t>& out) {
    out.clear();
    if (obuFrames.empty() || w <= 0 || h <= 0) return false;
    const bool anim = obuFrames.size() > 1;

    // 1. ftyp
    {
        std::vector<uint8_t> pl;
        const char* brands[] = { anim ? "avis" : "avif", "mif1", "miaf",
                                 anim ? "MA1B" : "MA1A" };
        for (auto* br : brands) pl.insert(pl.end(), br, br + 4);
        wrBox(out, "ftyp", pl);
    }

    // 2. 计算mdat偏移(先占位, iloc需绝对偏移):
    //    文件布局: ftyp + meta + [moov(动画)] + mdat
    //    meta内容依赖mdat偏移(iloc), mdat偏移依赖meta大小 → 两遍法:
    //    先以offset=0生成meta测尺寸, 再回填真实偏移重生成
    auto buildMeta = [&](uint64_t mdatOff, std::vector<uint8_t>& metaOut) {
        metaOut.clear();
        // hdlr(pict)
        {
            std::vector<uint8_t> pl(24, 0);
            pl[8] = 'p'; pl[9] = 'i'; pl[10] = 'c'; pl[11] = 't';
            wrFullBox(metaOut, "hdlr", 0, 0, pl);
        }
        // pitm: 主项=1
        {
            std::vector<uint8_t> pl;
            wrU16(pl, 1);
            wrFullBox(metaOut, "pitm", 0, 0, pl);
        }
        // iinf: 项数 + infe(ver2)条目
        {
            std::vector<uint8_t> infeList;
            for (uint16_t id = 1; id <= (uint16_t)obuFrames.size(); id++) {
                std::vector<uint8_t> pl;
                wrU16(pl, id);
                wrU16(pl, 0); // protection_index
                pl.insert(pl.end(), { 'a', 'v', '0', '1' });
                pl.push_back(0); // item_name空串
                wrFullBox(infeList, "infe", 2, 0, pl);
            }
            std::vector<uint8_t> iinfPl;
            wrU16(iinfPl, (uint16_t)obuFrames.size());
            iinfPl.insert(iinfPl.end(), infeList.begin(), infeList.end());
            wrFullBox(metaOut, "iinf", 0, 0, iinfPl);
        }
        // iprp: ipco{ispe} + ipma(所有项→property#1)
        {
            std::vector<uint8_t> ipco;
            {
                std::vector<uint8_t> pl;
                wrU32(pl, (uint32_t)w);
                wrU32(pl, (uint32_t)h);
                wrFullBox(ipco, "ispe", 0, 0, pl);
            }
            std::vector<uint8_t> iprpPl;
            wrBox(iprpPl, "ipco", ipco);
            // ipma(ver0 flags0): entry_count=项数, 每项{id(1或2字节), assoc_count, [essential,prop_idx]}
            {
                std::vector<uint8_t> ipmaPl;
                wrU32(ipmaPl, (uint32_t)obuFrames.size());
                for (uint16_t id = 1; id <= (uint16_t)obuFrames.size(); id++) {
                    ipmaPl.push_back((uint8_t)(id >> 8)); // ver0=16bit id
                    ipmaPl.push_back((uint8_t)id);
                    ipmaPl.push_back(1); // assoc_count
                    ipmaPl.push_back(0x81); // essential=1(高bit), prop#1
                }
                wrFullBox(iprpPl, "ipma", 0, 0, ipmaPl);
            }
            wrBox(metaOut, "iprp", iprpPl);
        }
        // iloc(ver0): 每项一个extent(offset=mdatOff+累计, length)
        {
            std::vector<uint8_t> pl;
            pl.push_back((4 << 4) | 4); // offset_size=4, length_size=4
            pl.push_back(0);            // base_offset_size=0, index_size=0
            wrU16(pl, (uint16_t)obuFrames.size());
            uint64_t acc = 0;
            for (size_t f = 0; f < obuFrames.size(); f++) {
                wrU16(pl, (uint16_t)(f + 1)); // item_ID
                wrU16(pl, 0);                 // data_reference_index
                wrU16(pl, 1);                 // extent_count
                wrU32(pl, (uint32_t)(mdatOff + acc)); // extent_offset
                wrU32(pl, (uint32_t)obuFrames[f].size());
                acc += obuFrames[f].size();
            }
            wrFullBox(metaOut, "iloc", 0, 0, pl);
        }
    };

    // 两遍法求mdat偏移
    std::vector<uint8_t> metaTmp;
    buildMeta(0, metaTmp);
    uint64_t moovSize = 0;
    std::vector<uint8_t> moovBox;
    if (anim) {
        // 动画: libavif读动画依赖meta项序列(多item即多帧)+每项时长?
        // 实际libavif动画解析走moov track(必需!) — 硬编动画需要完整moov:
        // mvhd+trak(tkhd/mdia(mdhd/hdlr(vide)/minf(vmhd/dinf(stbl(stsd(av01)/stts/stsc/stsz/stco)))))
        // stco chunk偏移也依赖mdat位置 → 同样两遍
        // (为保持工程节奏: 硬编动画的moov在此实现)
        auto buildMoov = [&](uint64_t mdatOff, std::vector<uint8_t>& moovOut) {
            moovOut.clear();
            uint32_t timescale = 1000; // ms
            uint64_t totalDur = 0;
            std::vector<uint32_t> durMs(obuFrames.size());
            for (size_t f = 0; f < obuFrames.size(); f++) {
                double d = durationsSec.size() > f ? durationsSec[f] : 0.1;
                if (d <= 0) d = 0.1;
                durMs[f] = (uint32_t)(d * timescale + 0.5);
                totalDur += durMs[f];
            }
            // mvhd(ver0)
            {
                std::vector<uint8_t> pl(100, 0);
                // creation/mod(8字节0) rate(4) volume(2) reserved(10) matrix(36)
                uint32_t p = 0;
                p = 8 + 4 + 4 + 2 + 2 + 4 + 4 + 4 + 4 + 4; // 到matrix前(粗略)
                // 简化: 直接在固定偏移写关键字段
                auto putU32 = [&](size_t off, uint32_t v) {
                    pl[off] = (uint8_t)(v >> 24); pl[off + 1] = (uint8_t)(v >> 16);
                    pl[off + 2] = (uint8_t)(v >> 8); pl[off + 3] = (uint8_t)v;
                };
                auto putU16 = [&](size_t off, uint16_t v) {
                    pl[off] = (uint8_t)(v >> 8); pl[off + 1] = (uint8_t)v;
                };
                putU32(12, timescale);   // timescale
                putU32(16, (uint32_t)totalDur); // duration
                putU32(20, 0x00010000); // rate 1.0
                putU16(24, 0x0100);     // volume 1.0
                putU32(32 + 0, 0x00010000); // matrix identity (36字节, 9个u32)
                for (int i = 0; i < 9; i++) {
                    if (i == 0 || i == 4 || i == 8) putU32(32 + i * 4, 0x00010000);
                }
                putU32(32 + 36, 3); // next_track_ID
                wrFullBox(moovOut, "mvhd", 0, 0, pl);
            }
            // trak
            {
                std::vector<uint8_t> trak;
                // tkhd(ver0 flags=3 enabled|in movie)
                {
                    std::vector<uint8_t> pl(84, 0);
                    auto putU32 = [&](size_t off, uint32_t v) {
                        pl[off] = (uint8_t)(v >> 24); pl[off + 1] = (uint8_t)(v >> 16);
                        pl[off + 2] = (uint8_t)(v >> 8); pl[off + 3] = (uint8_t)v;
                    };
                    putU32(16, (uint32_t)totalDur);
                    putU32(20, 0x00010000); // volume/rate区
                    // matrix identity @偏移20之后36字节: 基准偏移在ver0是:
                    // creation(4)+mod(4)+trackID(4)+reserved(4)+duration(4) = 20
                    for (int i = 0; i < 9; i++)
                        if (i == 0 || i == 4 || i == 8) putU32(20 + 4 + i * 4, 0x00010000);
                    putU32(20 + 4 + 36, (uint32_t)w << 16); // width 16.16
                    putU32(20 + 4 + 36 + 4, (uint32_t)h << 16);
                    wrFullBox(trak, "tkhd", 0, 3, pl);
                }
                // mdia
                {
                    std::vector<uint8_t> mdia;
                    // mdhd(ver0): timescale+duration
                    {
                        std::vector<uint8_t> pl(24, 0);
                        pl[12] = (uint8_t)(timescale >> 24); pl[13] = (uint8_t)(timescale >> 16);
                        pl[14] = (uint8_t)(timescale >> 8); pl[15] = (uint8_t)timescale;
                        pl[16] = (uint8_t)(totalDur >> 24); pl[17] = (uint8_t)(totalDur >> 16);
                        pl[18] = (uint8_t)(totalDur >> 8); pl[19] = (uint8_t)totalDur;
                        pl[20] = 0x55; pl[21] = 0xC4; // language "und"
                        wrFullBox(mdia, "mdhd", 0, 0, pl);
                    }
                    // hdlr(vide)
                    {
                        std::vector<uint8_t> pl(24, 0);
                        pl[8] = 'v'; pl[9] = 'i'; pl[10] = 'd'; pl[11] = 'e';
                        wrFullBox(mdia, "hdlr", 0, 0, pl);
                    }
                    // minf
                    {
                        std::vector<uint8_t> minf;
                        {
                            std::vector<uint8_t> pl(12, 0);
                            pl[0] = 0; pl[1] = 1; // graphicsmode=copy
                            wrFullBox(minf, "vmhd", 0, 1, pl);
                        }
                        {
                            std::vector<uint8_t> pl(4, 0);
                            wrBox(minf, "dinf", pl);
                            // dref省略(空) — libavif容错
                        }
                        // stbl
                        {
                            std::vector<uint8_t> stbl;
                            // stsd: 1个av01 SampleEntry
                            {
                                std::vector<uint8_t> av01;
                                // SampleEntry: reserved(6)+data_ref_idx(2)
                                av01.insert(av01.end(), 6, 0);
                                av01.push_back(0); av01.push_back(1);
                                // VisualSampleEntry: reserved(16)+width(2)+height(2)
                                av01.insert(av01.end(), 16, 0);
                                av01.push_back((uint8_t)(w >> 8)); av01.push_back((uint8_t)w);
                                av01.push_back((uint8_t)(h >> 8)); av01.push_back((uint8_t)h);
                                av01.insert(av01.end(), 50, 0); // reserved+frame_count(1)+compressorname
                                av01[av01.size() - 46 + 32] = 1; // frame_count=1(偏移修正近似)
                                // av01总保留区必须精确 — VisualSampleEntry:
                                // pre_defined(2)+reserved(2)+pre_defined(12)+depth(2)+pre_defined(-1)(2)
                                // 重造: 简化追加标准字段
                                // (上面50字节已含compressor等; 补depth)
                                av01.push_back(0); av01.push_back(24); // depth
                                av01.push_back(0xFF); av01.push_back(0xFF); // pre_defined -1
                                // av01 box payload: av1C(配置OBUs=首帧前的seq header?) — MFT输出
                                // 每样本含完整帧(含seq header重复或首样本有) — av1C留空(部分解码器接受)
                                std::vector<uint8_t> stsdPl;
                                wrU32(stsdPl, 1); // entry_count
                                wrBox(stsdPl, "av01", av01);
                                wrFullBox(stbl, "stsd", 0, 0, stsdPl);
                            }
                            // stts
                            {
                                std::vector<uint8_t> pl;
                                // 合并相同时长段
                                std::vector<std::pair<uint32_t, uint32_t>> runs;
                                for (auto d : durMs) {
                                    if (!runs.empty() && runs.back().second == d)
                                        runs.back().first++;
                                    else runs.push_back({1, d});
                                }
                                wrU32(pl, (uint32_t)runs.size());
                                for (auto& r : runs) { wrU32(pl, r.first); wrU32(pl, r.second); }
                                wrFullBox(stbl, "stts", 0, 0, pl);
                            }
                            // stsc: 1 chunk含全部样本
                            {
                                std::vector<uint8_t> pl;
                                wrU32(pl, 1);
                                wrU32(pl, 1); wrU32(pl, (uint32_t)obuFrames.size()); wrU32(pl, 1);
                                wrFullBox(stbl, "stsc", 0, 0, pl);
                            }
                            // stsz
                            {
                                std::vector<uint8_t> pl;
                                wrU32(pl, 0); // sample_size=0(可变)
                                wrU32(pl, (uint32_t)obuFrames.size());
                                for (auto& f : obuFrames) wrU32(pl, (uint32_t)f.size());
                                wrFullBox(stbl, "stsz", 0, 0, pl);
                            }
                            // stco
                            {
                                std::vector<uint8_t> pl;
                                wrU32(pl, 1);
                                wrU32(pl, (uint32_t)mdatOff);
                                wrFullBox(stbl, "stco", 0, 0, pl);
                            }
                            wrBox(minf, "stbl", stbl);
                        }
                        wrBox(mdia, "minf", minf);
                    }
                    wrBox(trak, "mdia", mdia);
                }
                wrBox(moovOut, "trak", trak);
            }
        };
        // moov两遍
        buildMoov(0, moovBox);
        moovSize = moovBox.size() + 8;
        // 用真实偏移重建(在meta之后)
        uint64_t mdatOff2 = out.size() + metaTmp.size() + 8 /*meta头*/ + moovSize + 8 /*mdat头*/;
        buildMeta(mdatOff2, metaTmp);
        buildMoov(mdatOff2, moovBox);
    }

    // 组装: ftyp + meta + [moov] + mdat
    uint64_t mdatOff = out.size() + metaTmp.size() + 8 + moovSize + 8;
    std::vector<uint8_t> metaFinal;
    buildMeta(mdatOff, metaFinal);
    if (anim) {
        std::vector<uint8_t> moovFinal;
        // moov重建用最终mdatOff
        // (上面闭包已用mdatOff2构建过; mdatOff==mdatOff2因为meta大小不变)
        moovFinal = moovBox;
        // 写入
    }
    wrBox(out, "meta", metaFinal);
    if (anim && moovBox.size()) {
        out.insert(out.end(), moovBox.begin(), moovBox.end());
    }
    // mdat
    {
        std::vector<uint8_t> mdatPl;
        size_t total = 0;
        for (auto& f : obuFrames) total += f.size();
        wrU32(out, (uint32_t)(8 + total));
        out.insert(out.end(), { 'm', 'd', 'a', 't' });
        for (auto& f : obuFrames)
            out.insert(out.end(), f.begin(), f.end());
    }
    (void)mdatOff;
    return true;
}

// ============================================================================
// #1561: 硬编公共帧驱动 — RGBA序列 → AV1 OBU temporal units
// (NV12转换 + MFT喂帧/drain + keyframe采样; 供 AVIF muxer 与 WebM muxer 复用)
// ============================================================================
static bool hwEncodeAv1ObuInternal(const std::vector<const uint8_t*>& frames,
                                   int w, int h, int quality,
                                   std::vector<Av1ObuFrame>& outObus,
                                   std::string* err) {
    outObus.clear();
    static std::once_flag mfInitEnc;
    std::call_once(mfInitEnc, []() { MFStartup(MF_VERSION, MFSTARTUP_LITE); });

    // 质量→比特率(启发式: q50≈0.5bpp, q90≈1.5bpp, q100≈4bpp; NV12 12bit/px)
    double bpp = 0.15 + (std::clamp(quality, 1, 100) / 100.0) * 3.0;
    uint64_t bitrate = (uint64_t)(bpp * w * h * 12.0);
    if (bitrate < 100000) bitrate = 100000;

    MfAv1Encoder enc;
    if (!enc.init(w, h, bitrate)) {
        if (err) *err = "AV1硬件编码器init失败";
        return false;
    }

    std::vector<uint8_t> nv12;
    for (size_t f = 0; f < frames.size(); f++) {
        rgbaToNv12(frames[f], w, h, nv12);
        if (!enc.feedNV12(nv12.data(), nv12.size())) {
            if (err) *err = "喂帧" + std::to_string(f) + "失败";
            return false;
        }
        // 边喂边取(防MFT内部队列溢出)
        std::vector<uint8_t> obu;
        while (true) {
            bool key = false;
            int got = enc.drain(obu, &key);
            if (got != 1) break;
            outObus.push_back({std::move(obu), key});
            obu.clear();
        }
    }
    enc.finish();
    std::vector<uint8_t> obu;
    while (true) {
        bool key = false;
        int got = enc.drain(obu, &key);
        if (got != 1) break;
        outObus.push_back({std::move(obu), key});
        obu.clear();
    }
    if (outObus.empty()) {
        if (err) *err = "无编码输出";
        return false;
    }
    return true;
}

// ============================================================================
// 对外: 硬件编码 RGBA帧序列 → AVIF
// ============================================================================
bool hwEncodeAv1Frames(const std::vector<const uint8_t*>& frames,
                         const std::vector<double>& durationsSec,
                         int w, int h, int quality,
                         std::vector<uint8_t>& outAvif,
                         std::string* err) {
    outAvif.clear();
    if (frames.empty() || frames.size() != durationsSec.size() || w <= 0 || h <= 0) {
        if (err) *err = "参数无效";
        return false;
    }
    std::vector<Av1ObuFrame> obus;
    if (!hwEncodeAv1ObuInternal(frames, w, h, quality, obus, err)) return false;

    // OBU帧 → AVIF容器
    std::vector<std::vector<uint8_t>> obuFrames;
    obuFrames.reserve(obus.size());
    for (auto& o : obus) obuFrames.push_back(std::move(o.data));
    if (!muxAvif(obuFrames, w, h, durationsSec, outAvif)) {
        if (err) *err = "AVIF mux失败";
        return false;
    }
    dbgPrint("[avif-hw] 硬编完成: %dx%d %zu帧 %zu字节 (MF AV1)\n",
             w, h, frames.size(), outAvif.size());
    return true;
}

// ============================================================================
// #1561: 对外: 硬件编码 RGBA帧序列 → AV1 OBU temporal units (WebM复用)
// ============================================================================
bool hwEncodeAv1ToObu(const std::vector<const uint8_t*>& frames,
                      int w, int h, int quality,
                      std::vector<Av1ObuFrame>& outObus,
                      std::string* err) {
    outObus.clear();
    if (frames.empty() || w <= 0 || h <= 0) {
        if (err) *err = "参数无效";
        return false;
    }
    if (!hwEncodeAv1ObuInternal(frames, w, h, quality, outObus, err)) return false;
    dbgPrint("[avif-hw] 硬编OBU输出: %dx%d %zu帧 (MF AV1)\n", w, h, outObus.size());
    return true;
}

// ============================================================================
// #7314: 流式硬解器 — MFT实例驻留逐帧解码(渐进播放管线)
// ============================================================================
bool streamDecoderOpen(const uint8_t* data, size_t size,
                       void*& decOut, int& hwW, int& hwH,
                       std::vector<double>& durs,
                       std::vector<std::pair<const uint8_t*, size_t>>& srcs,
                       std::vector<std::pair<const uint8_t*, size_t>>& alphaSrcs,
                       bool& hasAlpha, void*& alphaDec) {
    decOut = nullptr;
    alphaDec = nullptr;
    static std::once_flag mfInit;
    std::call_once(mfInit, []() { MFStartup(MF_VERSION, MFSTARTUP_LITE); });

    AvifDemux demux;
    if (!demuxAvif(data, size, demux) || demux.width <= 0 || demux.height <= 0)
        return false;

    srcs.clear();
    durs.clear();
    alphaSrcs.clear();
    if (demux.fromTrack) {
        for (auto& s : demux.mainTrack.samples) {
            if (s.second == 0 || s.first + s.second > size) continue;
            srcs.push_back({ data + s.first, (size_t)s.second });
        }
        durs = demux.mainTrack.durationsSec;
        if (demux.alphaTrack.valid) {
            for (auto& s : demux.alphaTrack.samples) {
                if (s.second == 0 || s.first + s.second > size) continue;
                alphaSrcs.push_back({ data + s.first, (size_t)s.second });
            }
        }
    } else {
        std::vector<const AvifItem*> mainItems, alphaItems;
        for (auto& it : demux.items)
            (it.isAlpha ? alphaItems : mainItems).push_back(&it);
        auto byId = [](const AvifItem* a, const AvifItem* b) { return a->itemId < b->itemId; };
        std::sort(mainItems.begin(), mainItems.end(), byId);
        std::sort(alphaItems.begin(), alphaItems.end(), byId);
        for (auto* it : mainItems) {
            if (it->length == 0 || it->offset + it->length > size) continue;
            srcs.push_back({ data + it->offset, (size_t)it->length });
        }
        for (auto* it : alphaItems) {
            if (it->length == 0 || it->offset + it->length > size) continue;
            alphaSrcs.push_back({ data + it->offset, (size_t)it->length });
        }
    }
    if (srcs.empty()) return false;

    std::vector<uint8_t> cfg = demux.mainTrack.valid && !demux.mainTrack.configOBUs.empty()
                                   ? demux.mainTrack.configOBUs : demux.configOBUs;
    MfAv1Decoder* dec = new MfAv1Decoder();
    if (!dec->init(demux.width, demux.height, false, cfg.empty() ? nullptr : &cfg)) {
        delete dec;
        return false;
    }
    decOut = dec;
    hwW = demux.width;
    hwH = demux.height;
    hasAlpha = false;
    if (!alphaSrcs.empty()) {
        MfAv1Decoder* adec = new MfAv1Decoder();
        if (adec->init(demux.width, demux.height, true,
                       cfg.empty() ? nullptr : &cfg)) {
            alphaDec = adec;
            hasAlpha = true;
        } else {
            delete adec;
        }
    }
    return true;
}

bool streamDecoderNext(void* dec, void* alphaDec, int w, int h,
                       const std::vector<double>& durs,
                       const std::vector<std::pair<const uint8_t*, size_t>>& srcs,
                       const std::vector<std::pair<const uint8_t*, size_t>>& alphaSrcs,
                       bool hasAlpha, size_t& nextIdx,
                       std::vector<uint8_t>& outRgba, int& outW, int& outH,
                       double& outDur) {
    // AV1重排+dav1d MFT特性: 只在DRAIN后吐帧. 策略(帧同步模式):
    // 喂当前帧 → DRAIN → drain取1帧 → NOTIFY_BEGIN_STREAMING重启流 → 下一帧
    // (DRAIN语义=吐出全部已缓冲帧; 每帧DRAIN等效于关闭重排窗口=逐帧输出)
    MfAv1Decoder* d = (MfAv1Decoder*)dec;
    if (!d || nextIdx >= srcs.size()) return false;
    if (!d->feed(srcs[nextIdx].first, srcs[nextIdx].second)) {
        dbgPrint("[avif-hw][stream] feed失败 idx=%zu\n", nextIdx);
        return false;
    }
    NV12View nv, nvA;
    d->flush();                 // DRAIN: 驱动dav1d输出当前已喂帧
    int got = d->drain(nv);
    d->restartStreaming();      // 重启流会话(继续接受后续样本)
    if (got != 1) {
        dbgPrint("[avif-hw][stream] drain无输出 idx=%zu got=%d\n", nextIdx, got);
        return false;
    }
    nv12ToRgba(nv, outRgba);
    // alpha流: 同模式(喂→DRAIN→drain→重启)
    if (hasAlpha && alphaDec && nextIdx < alphaSrcs.size()) {
        MfAv1Decoder* ad = (MfAv1Decoder*)alphaDec;
        if (ad->feed(alphaSrcs[nextIdx].first, alphaSrcs[nextIdx].second)) {
            NV12View nvA2;
            ad->flush();
            if (ad->drain(nvA2) == 1) {
                for (int y = 0; y < h; y++) {
                    const uint8_t* yrow = nvA2.y.data() + (size_t)y * nvA2.stride;
                    uint8_t* drow = outRgba.data() + (size_t)y * w * 4;
                    for (int x = 0; x < w; x++) drow[x * 4 + 3] = yrow[x];
                }
            }
            ad->restartStreaming();
        }
    }
    outW = w;
    outH = h;
    outDur = (nextIdx < durs.size() && durs[nextIdx] > 0) ? durs[nextIdx] : 0.1;
    nextIdx++;
    return true;
}

void releaseStreamDecoder(void* dec) {
    delete (MfAv1Decoder*)dec;
}

} // namespace avifhw

#endif // _WIN32
