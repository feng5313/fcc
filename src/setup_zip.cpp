#include "setup_zip.h"

#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz/miniz.h"

#include <cstring>
#include <string>

static void ap16(std::vector<uint8_t>& o, uint16_t v) {
    o.push_back((uint8_t)v);
    o.push_back((uint8_t)(v >> 8));
}
static void ap32(std::vector<uint8_t>& o, uint32_t v) {
    ap16(o, (uint16_t)v);
    ap16(o, (uint16_t)(v >> 16));
}
static uint16_t ru16(const uint8_t* p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}
static uint32_t ru32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

uint32_t setupCrc32(const uint8_t* d, size_t n) {
    return (uint32_t)mz_crc32(0, d, n);
}

static bool rawDeflate(const uint8_t* in, size_t n, std::vector<uint8_t>& out) {
    if (n == 0) {
        out.clear();
        return true;
    }
    if (n > 0xFFFFFFFFu) return false;
    mz_stream s{};
    if (mz_deflateInit2(&s, MZ_BEST_COMPRESSION, MZ_DEFLATED, -MZ_DEFAULT_WINDOW_BITS,
                        9, MZ_DEFAULT_STRATEGY) != MZ_OK)
        return false;
    // 与 mz_deflateBound 同一对上界, 用 64 位计算避免 unsigned long 乘法溢出。
    size_t bound = 128 + (n * 110) / 100;
    size_t bound2 = 128 + n + ((n / (31 * 1024)) + 1) * 5;
    if (bound2 > bound) bound = bound2;
    if (bound > 0xFFFFFFFFu) {
        mz_deflateEnd(&s);
        return false;
    }
    out.resize(bound);
    s.next_in = in;
    s.avail_in = (unsigned int)n;
    s.next_out = out.data();
    s.avail_out = (unsigned int)out.size();
    int st;
    do {
        st = mz_deflate(&s, MZ_FINISH);
    } while (st == MZ_OK);
    size_t got = (size_t)s.total_out;
    mz_deflateEnd(&s);
    if (st != MZ_STREAM_END) return false;
    out.resize(got);
    return true;
}

static bool rawInflate(const uint8_t* in, size_t n, size_t usz, std::vector<uint8_t>& out) {
    if (usz == 0) {
        out.clear();
        return n == 0;
    }
    if (n > 0xFFFFFFFFu || usz > 0xFFFFFFFFu) return false;
    out.resize(usz);
    mz_stream s{};
    if (mz_inflateInit2(&s, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) return false;
    s.next_in = in;
    s.avail_in = (unsigned int)n;
    s.next_out = out.data();
    s.avail_out = (unsigned int)usz;
    int st;
    do {
        st = mz_inflate(&s, MZ_FINISH);
    } while (st == MZ_OK);
    bool ok = st == MZ_STREAM_END && (size_t)s.total_out == usz;
    mz_inflateEnd(&s);
    if (!ok) out.clear();
    return ok;
}

bool setupZipWrite(const SetupZipItem* items, size_t n, std::vector<uint8_t>& out) {
    struct Part {
        std::string name;
        std::vector<uint8_t> comp;
        uint32_t crc = 0;
        uint32_t usz = 0;
        uint16_t method = 0;
        uint32_t localOff = 0;
    };
    std::vector<Part> parts;
    parts.reserve(n);
    for (size_t i = 0; i < n; i++) {
        const SetupZipItem& it = items[i];
        if (!it.name || !it.name[0] || std::strlen(it.name) > 200) return false;
        if (it.size && !it.data) return false;
        if (it.size > 0xFFFFFFFFu) return false;
        Part p;
        p.name = it.name;
        p.usz = (uint32_t)it.size;
        p.crc = it.size ? setupCrc32(it.data, it.size) : 0;
        if (it.store || it.size == 0) {
            p.method = 0;
            p.comp.assign(it.data, it.data + it.size);
        } else {
            std::vector<uint8_t> c;
            if (!rawDeflate(it.data, it.size, c)) return false;
            if (c.size() >= it.size) {
                p.method = 0;
                p.comp.assign(it.data, it.data + it.size);
            } else {
                p.method = 8;
                p.comp = std::move(c);
            }
        }
        if (p.comp.size() > 0xFFFFFFFFu) return false;
        parts.push_back(std::move(p));
    }

    out.clear();
    for (auto& p : parts) {
        p.localOff = (uint32_t)out.size();
        ap32(out, 0x04034b50u);
        ap16(out, 20);
        ap16(out, 0);
        ap16(out, p.method);
        ap16(out, 0);
        ap16(out, 0);
        ap32(out, p.crc);
        ap32(out, (uint32_t)p.comp.size());
        ap32(out, p.usz);
        ap16(out, (uint16_t)p.name.size());
        ap16(out, 0);
        out.insert(out.end(), p.name.begin(), p.name.end());
        out.insert(out.end(), p.comp.begin(), p.comp.end());
    }
    uint32_t cdOff = (uint32_t)out.size();
    for (const auto& p : parts) {
        ap32(out, 0x02014b50u);
        ap16(out, 20);
        ap16(out, 20);
        ap16(out, 0);
        ap16(out, p.method);
        ap16(out, 0);
        ap16(out, 0);
        ap32(out, p.crc);
        ap32(out, (uint32_t)p.comp.size());
        ap32(out, p.usz);
        ap16(out, (uint16_t)p.name.size());
        ap16(out, 0);
        ap16(out, 0);
        ap16(out, 0);
        ap16(out, 0);
        ap32(out, 0);
        ap32(out, p.localOff);
        out.insert(out.end(), p.name.begin(), p.name.end());
    }
    uint32_t cdSize = (uint32_t)out.size() - cdOff;
    ap32(out, 0x06054b50u);
    ap16(out, 0);
    ap16(out, 0);
    ap16(out, (uint16_t)parts.size());
    ap16(out, (uint16_t)parts.size());
    ap32(out, cdSize);
    ap32(out, cdOff);
    ap16(out, 0);
    return true;
}

bool setupZipLocate(const uint8_t* file, size_t n, size_t* zipStart) {
    if (!file || n < 22 || !zipStart) return false;
    size_t scan = n > (size_t)65557 ? n - (size_t)65557 : 0;
    size_t eocd = (size_t)-1;
    for (size_t i = n - 22;;) {
        if (file[i] == 0x50 && file[i + 1] == 0x4b && file[i + 2] == 0x05 &&
            file[i + 3] == 0x06) {
            eocd = i;
            break;
        }
        if (i == scan) break;
        --i;
    }
    if (eocd == (size_t)-1 || eocd + 22 > n) return false;
    uint16_t disks = ru16(file + eocd + 4);
    uint16_t nent = ru16(file + eocd + 10);
    uint32_t cdSize = ru32(file + eocd + 12);
    uint32_t cdOff = ru32(file + eocd + 16);
    uint16_t comment = ru16(file + eocd + 20);
    if (disks != 0 || nent == 0 || nent == 0xFFFF) return false;
    if ((size_t)cdSize + cdOff > eocd) return false;
    if (eocd + 22 + comment > n) return false;
    size_t start = eocd - (size_t)cdSize - cdOff;
    if (start + cdOff + 4 > n) return false;
    if (file[start + cdOff] != 0x50 || file[start + cdOff + 1] != 0x4b ||
        file[start + cdOff + 2] != 0x01 || file[start + cdOff + 3] != 0x02)
        return false;
    *zipStart = start;
    return true;
}

bool setupZipList(const uint8_t* file, size_t n, size_t zipStart,
                  std::vector<SetupZipEnt>& ents) {
    ents.clear();
    if (!file || zipStart >= n || n - zipStart < 22) return false;
    const uint8_t* z = file + zipStart;
    size_t zn = n - zipStart;
    size_t eocd = (size_t)-1;
    size_t scan = zn > (size_t)65557 ? zn - (size_t)65557 : 0;
    for (size_t i = zn - 22;;) {
        if (z[i] == 0x50 && z[i + 1] == 0x4b && z[i + 2] == 0x05 && z[i + 3] == 0x06) {
            eocd = i;
            break;
        }
        if (i == scan) break;
        --i;
    }
    if (eocd == (size_t)-1) return false;
    uint16_t nent = ru16(z + eocd + 10);
    uint32_t cdSize = ru32(z + eocd + 12);
    uint32_t cdOff = ru32(z + eocd + 16);
    if ((size_t)cdOff + cdSize > zn) return false;
    size_t pos = cdOff;
    size_t cdEnd = (size_t)cdOff + cdSize;
    ents.reserve(nent);
    for (uint16_t i = 0; i < nent; i++) {
        if (pos + 46 > cdEnd) return false;
        if (z[pos] != 0x50 || z[pos + 1] != 0x4b || z[pos + 2] != 0x01 || z[pos + 3] != 0x02)
            return false;
        SetupZipEnt e{};
        e.method = ru16(z + pos + 10);
        e.crc = ru32(z + pos + 16);
        e.compSize = ru32(z + pos + 20);
        e.uncompSize = ru32(z + pos + 24);
        uint16_t nameLen = ru16(z + pos + 28);
        uint16_t extraLen = ru16(z + pos + 30);
        uint16_t commentLen = ru16(z + pos + 32);
        uint32_t localOff = ru32(z + pos + 42);
        if (nameLen == 0 || nameLen >= sizeof(e.name)) return false;
        if (pos + 46 + nameLen + extraLen + commentLen > cdEnd) return false;
        memcpy(e.name, z + pos + 46, nameLen);
        e.name[nameLen] = 0;
        if ((size_t)localOff + 30 > zn) return false;
        const uint8_t* lh = z + localOff;
        if (lh[0] != 0x50 || lh[1] != 0x4b || lh[2] != 0x03 || lh[3] != 0x04) return false;
        uint16_t ln = ru16(lh + 26);
        uint16_t le = ru16(lh + 28);
        size_t dataOff = (size_t)localOff + 30 + ln + le;
        if (dataOff + e.compSize > zn) return false;
        e.dataOff = zipStart + dataOff;
        ents.push_back(e);
        pos += 46 + nameLen + extraLen + commentLen;
    }
    return true;
}

bool setupZipExtract(const uint8_t* file, size_t n, const SetupZipEnt& ent,
                     std::vector<uint8_t>& out) {
    if (!file || ent.dataOff > n || (size_t)ent.compSize > n - ent.dataOff) return false;
    if (ent.uncompSize > 512u * 1024u * 1024u) return false;
    const uint8_t* src = file + ent.dataOff;
    bool ok = false;
    if (ent.method == 0) {
        if (ent.compSize != ent.uncompSize) return false;
        out.assign(src, src + ent.compSize);
        ok = true;
    } else if (ent.method == 8) {
        ok = rawInflate(src, ent.compSize, ent.uncompSize, out);
    }
    if (!ok) return false;
    if (ent.uncompSize && setupCrc32(out.data(), out.size()) != ent.crc) {
        out.clear();
        return false;
    }
    return true;
}
