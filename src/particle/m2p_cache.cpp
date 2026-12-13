// ============================================================================
// m2p_cache.cpp — model_to_particle 磁盘缓存实现
//
// 二进制格式(小端原生布局, 同particle_mesh.cache风格):
//   mesh: "M2PM"|ver|fpLen|fp|texNameLen|texName|nVars|
//         每变体: nVerts|verts(nVerts×32B)|5×f32阈值|uvRaw u8|nParts|
//                 每部件: nameLen|name|start i32|count i32|bmin×3|bmax×3|uvmin×2|uvmax×2
//   tex:  "M2PT"|ver|fpLen|fp|nameLen|name|w i32|h i32|rgba(w*h×4B)
// 防御: 全部读返回值校验; 计数上限(总顶点4M/部件4K/名字256B)防异常分配;
//       fp串内容与文件名双向校验。
// ============================================================================
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "crt_safe.h"
#include "m2p_cache.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "log.h"
#include "../str_convert.h"
#include "cache_paths.h"
#include "../fpk.h"              // vfsStat/listDir 磁盘miss后fpk包回退

#ifdef _WIN32
#include <windows.h>          // GetModuleFileNameA(缓存目录定位)
#endif

namespace fs = std::filesystem;

namespace particles {

namespace {

const uint32_t M2P_MESH_MAGIC = 0x4D32504DU;  // "M2PM" (LE)
const uint32_t M2P_TEX_MAGIC  = 0x4D325054U;  // "M2PT" (LE)
// 格式/语义版本(指纹盐) — 结构或参数序列化变更时+1强制重建
const uint32_t M2P_VER = 1;

// ── FNV-1a 64bit(引用累加 — 按值传参会丢弃哈希状态=全指纹坍缩同一值) ──────
void fnv1a(uint64_t& h, const void* data, size_t n) {
    const unsigned char* p = (const unsigned char*)data;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 0x100000001B3ULL;
    }
}
void fnvStr(uint64_t& h, const std::string& s) {
    fnv1a(h, s.data(), s.size());
    fnv1a(h, "|", 1);
}
void fnvF(uint64_t& h, float v) { fnv1a(h, &v, 4); fnv1a(h, "|", 1); }
void fnvI(uint64_t& h, int64_t v) { fnv1a(h, &v, 8); fnv1a(h, "|", 1); }

std::string hex16(uint64_t v) {
    char buf[17];
    snprintf(buf, sizeof buf, "%016llx", (unsigned long long)v);
    return buf;
}

// ── 缓存目录(exe目录\.cache\m2p, 惰性创建) ─────────────────────────────────
std::string cacheDir(bool create) {
    static std::string dir;
    if (dir.empty())
        dir = fccCacheDir() + "/m2p";
    if (create) {
        fccEnsureCacheDir();
        std::error_code ec;
        fs::create_directories(fcc::utf8ToPath(dir), ec);
    }
    return dir;
}

// 超量淘汰: 文件数>上限时按last_write_time删最旧(惰性, 仅save时执行)
const size_t M2P_MAX_FILES = 256;
void evictIfNeeded() {
    std::string dir = cacheDir(false);
    if (dir.empty()) return;
    std::error_code ec;
    std::vector<std::pair<uint64_t, fs::path>> files;
    for (auto it = fs::directory_iterator(fcc::utf8ToPath(dir), ec);
         it != fs::directory_iterator(); it.increment(ec)) {
        if (ec) break;
        if (!it->is_regular_file(ec)) continue;
        std::string n = fcc::pathToUtf8(it->path().filename());
        auto endsWith = [&n](const char* suf) {
            size_t sn = strlen(suf);
            return n.size() >= sn && n.compare(n.size() - sn, sn, suf) == 0;
        };
        if (!endsWith(".mesh") && !endsWith(".tex")) continue;
        auto t = it->last_write_time(ec);
        if (ec) continue;
        files.push_back({(uint64_t)t.time_since_epoch().count(), it->path()});
    }
    if (files.size() <= M2P_MAX_FILES) return;
    std::sort(files.begin(), files.end());
    size_t del = files.size() - M2P_MAX_FILES;
    for (size_t i = 0; i < del; ++i)
        fs::remove(files[i].second, ec);
}

// ── 基础读写(返回false=IO/格式错) ──────────────────────────────────────────
bool wU32(FILE* f, uint32_t v) { return fwrite(&v, 4, 1, f) == 1; }
bool rU32(FILE* f, uint32_t& v) { return fread(&v, 4, 1, f) == 1; }
bool wF32(FILE* f, float v) { return fwrite(&v, 4, 1, f) == 1; }
bool rF32(FILE* f, float& v) { return fread(&v, 4, 1, f) == 1; }
bool wStr(FILE* f, const std::string& s) {
    uint32_t n = (uint32_t)s.size();
    return wU32(f, n) && (n == 0 || fwrite(s.data(), 1, n, f) == n);
}
bool rStr(FILE* f, std::string& s, uint32_t cap) {
    uint32_t n = 0;
    if (!rU32(f, n) || n > cap) return false;
    s.resize(n);
    return n == 0 || fread(&s[0], 1, n, f) == n;
}

// 头部(魔数+版本+指纹双向校验)
bool wHead(FILE* f, uint32_t magic, const std::string& fp) {
    return wU32(f, magic) && wU32(f, M2P_VER) && wStr(f, fp);
}
bool rHead(FILE* f, uint32_t magic, const std::string& fp) {
    uint32_t m = 0, v = 0;
    std::string s;
    if (!rU32(f, m) || m != magic) return false;
    if (!rU32(f, v) || v != M2P_VER) return false;
    if (!rStr(f, s, 128) || s != fp) return false;
    return true;
}

} // namespace

// ── 文件身份 ───────────────────────────────────────────────────────────────
// 磁盘 miss(如扩展 res 目录打包成 res.fpk)时回退 fpk 包内条目
// (size+unix mtime) — 恢复 m2p 磁盘缓存指纹链; 磁盘路径保持原 file_time
// ticks, 已有缓存零失效。
bool m2pFileIdentity(const std::string& path, uint64_t& size, int64_t& mtime) {
    std::error_code ec;
    fs::path p = fcc::utf8ToPath(path);
    if (!fs::exists(p, ec) || ec) {
        int64_t mt = 0, sz = 0;
        if (fpk::vfsStat(path, mt, sz)) {
            size = (uint64_t)sz;
            mtime = mt;
            return true;
        }
        return false;
    }
    auto st = fs::status(p, ec);
    if (ec || st.type() != fs::file_type::regular) {
        int64_t mt = 0, sz = 0;
        if (fpk::vfsStat(path, mt, sz)) {
            size = (uint64_t)sz;
            mtime = mt;
            return true;
        }
        return false;
    }
    auto sz = fs::file_size(p, ec);
    if (ec) return false;
    auto t = fs::last_write_time(p, ec);
    if (ec) return false;
    size = (uint64_t)sz;
    mtime = (int64_t)t.time_since_epoch().count();
    return true;
}

// ── 指纹 ───────────────────────────────────────────────────────────────────
// tex_dirs贴图文件清单digest: mesh缓存条目bake解析贴图名, 而贴图名
// 由目录内实际文件决定(主干匹配, 扩展名任意) — 贴图改名/换格式必须
// 失效mesh缓存。仅统计图像扩展名文件(排除dims.json等数据文件触碰目录mtime
// 造成无谓失效), 小写名排序后(名,size,mtime)逐项FNV, 目录序=调用方序。
// 磁盘目录不存在(res打包成fpk)时回退枚举包内条目 — 否则恒空digest
// 会让"贴图换包"错误命中旧mesh缓存。
uint64_t m2pTexDirsDigest(const std::vector<std::string>& texDirs) {
    static const char* kImgExt[] = {
        ".png", ".jpg", ".jpeg", ".jfif", ".bmp", ".tga", ".webp",
        ".gif", ".tif", ".tiff", ".hdr", ".pic", ".pnm", ".psd", ".psb",
        ".avif", nullptr };
    struct Ent { std::string n; uint64_t sz; int64_t mt; };
    uint64_t h = 0xCBF29CE484222325ULL;
    for (const auto& d : texDirs) {
        std::vector<Ent> ents;
        std::error_code ec;
        bool onDisk = fs::is_directory(fcc::utf8ToPath(d), ec) && !ec;
        if (onDisk) {
            for (auto it = fs::directory_iterator(fcc::utf8ToPath(d), ec);
                 it != fs::directory_iterator(); it.increment(ec)) {
                if (ec) break;
                if (!it->is_regular_file(ec) || ec) continue;
                std::string n = fcc::pathToUtf8(it->path().filename());
                for (auto& c : n) c = (char)tolower((unsigned char)c);
                bool img = false;
                for (int i = 0; kImgExt[i]; ++i) {
                    size_t sn = strlen(kImgExt[i]);
                    if (n.size() >= sn &&
                        n.compare(n.size() - sn, sn, kImgExt[i]) == 0) {
                        img = true;
                        break;
                    }
                }
                if (!img) continue;
                auto sz = it->file_size(ec);
                if (ec) continue;
                auto t = it->last_write_time(ec);
                if (ec) continue;
                ents.push_back({n, (uint64_t)sz,
                                (int64_t)t.time_since_epoch().count()});
            }
        } else {
            std::vector<fpk::DirEnt> pk;
            fpk::listDir(d, pk);
            for (const auto& e : pk) {
                if (e.isDir) continue;
                std::string n = e.name;
                for (auto& c : n) c = (char)tolower((unsigned char)c);
                bool img = false;
                for (int i = 0; kImgExt[i]; ++i) {
                    size_t sn = strlen(kImgExt[i]);
                    if (n.size() >= sn &&
                        n.compare(n.size() - sn, sn, kImgExt[i]) == 0) {
                        img = true;
                        break;
                    }
                }
                if (!img) continue;
                ents.push_back({n, (uint64_t)e.size, e.mtimeUnix});
            }
        }
        std::sort(ents.begin(), ents.end(),
                  [](const Ent& a, const Ent& b) { return a.n < b.n; });
        fnvStr(h, d);
        fnvI(h, (int64_t)ents.size());
        for (const auto& e : ents) {
            fnvStr(h, e.n);
            fnvI(h, (int64_t)e.sz);
            fnvI(h, e.mt);
        }
    }
    return h;
}

std::string m2pMeshFp(const std::string& path, uint64_t fSize, int64_t fMtime,
                      int model, const std::string& texOverride,
                      const FbxMeshBuildParams& bp, int meshIdx,
                      bool placeholder, uint64_t texDirDigest) {
    uint64_t h = 0xCBF29CE484222325ULL;
    fnvI(h, M2P_VER);
    fnvStr(h, path);
    fnvI(h, (int64_t)fSize);
    fnvI(h, fMtime);
    fnvI(h, model);              // model序号(显式贴图名聚合时=-1)
    fnvStr(h, texOverride);
    fnvI(h, meshIdx);
    fnvI(h, placeholder ? 1 : 0);
    fnvI(h, bp.yawQuarters);
    fnvF(h, bp.fitLength);
    fnvF(h, bp.uvBodyU);
    fnvI(h, bp.uvWrap ? 1 : 0);
    fnvF(h, bp.uvTile[0]);
    fnvF(h, bp.uvTile[1]);
    fnvI(h, bp.uvRaw ? 1 : 0);
    fnvI(h, bp.flipY ? 1 : 0);
    fnvI(h, bp.maxTris);
    fnvI(h, bp.wantAnim ? 1 : 0);
    fnvI(h, (int64_t)bp.fsScale.size());   // 非空时调用方应禁用缓存(防御记录)
    fnvI(h, (int64_t)texDirDigest);        // 贴图清单digest
    return hex16(h);
}

std::string m2pTexFp(const std::string& path, uint64_t fSize, int64_t fMtime,
                     const std::string& texName,
                     const std::vector<std::string>& texDirs,
                     const std::string& keysSig, float dilate) {
    uint64_t h = 0xCBF29CE484222325ULL;
    fnvI(h, M2P_VER);
    fnvStr(h, path);
    fnvI(h, (int64_t)fSize);
    fnvI(h, fMtime);
    fnvStr(h, texName);
    // 外部贴图文件身份(loadFbxScene按tex_dirs/<贴图名>解析): 内容变更→指纹变
    for (const auto& d : texDirs) {
        std::error_code ec;
        fs::path tp = fcc::utf8ToPath(d) / fcc::utf8ToPath(texName);
        if (fs::exists(tp, ec) && !ec) {
            auto sz = fs::file_size(tp, ec);
            if (!ec) fnvI(h, (int64_t)sz);
            auto t = fs::last_write_time(tp, ec);
            if (!ec) fnvI(h, (int64_t)t.time_since_epoch().count());
        }
    }
    fnvStr(h, keysSig);
    fnvF(h, dilate);
    return hex16(h);
}

// ── mesh存取 ───────────────────────────────────────────────────────────────
bool m2pSaveMesh(const std::string& fp, const std::vector<FbxMeshVarResult>& vars,
                 const std::string& texName) {
    std::string dir = cacheDir(true);
    if (dir.empty() || vars.empty()) return false;
    std::string path = dir + "\\" + fp + ".mesh";
    FILE* f = fcc::fileOpen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = wHead(f, M2P_MESH_MAGIC, fp) && wStr(f, texName) &&
              wU32(f, (uint32_t)vars.size());
    for (const auto& v : vars) {
        ok = ok && wU32(f, (uint32_t)v.verts.size());
        if (!v.verts.empty())
            ok = ok && fwrite(v.verts.data(), sizeof(MeshVertex),
                              v.verts.size(), f) == v.verts.size();
        ok = ok && wF32(f, v.tailZ) && wF32(f, v.pectZ0) && wF32(f, v.pectZ1) &&
              wF32(f, v.pectX) && wF32(f, v.bodyHalfW);
        uint8_t uvRaw = v.uvRaw ? 1 : 0;
        ok = ok && fwrite(&uvRaw, 1, 1, f) == 1;
        ok = ok && wU32(f, (uint32_t)v.parts.size());
        for (const auto& p : v.parts) {
            ok = ok && wStr(f, p.name) && wU32(f, (uint32_t)p.start) &&
                  wU32(f, (uint32_t)p.count);
            for (int i = 0; i < 3; ++i) ok = ok && wF32(f, p.bmin[i]);
            for (int i = 0; i < 3; ++i) ok = ok && wF32(f, p.bmax[i]);
            for (int i = 0; i < 2; ++i) ok = ok && wF32(f, p.uvmin[i]);
            for (int i = 0; i < 2; ++i) ok = ok && wF32(f, p.uvmax[i]);
        }
        if (!ok) break;
    }
    fclose(f);
    if (!ok) { remove(path.c_str()); return false; }
    evictIfNeeded();
    return true;
}

bool m2pLoadMesh(const std::string& fp, std::vector<FbxMeshVarResult>& vars,
                 std::string& texName) {
    std::string dir = cacheDir(false);
    if (dir.empty()) return false;
    FILE* f = fcc::fileOpen((dir + "\\" + fp + ".mesh").c_str(), "rb");
    if (!f) return false;
    bool ok = rHead(f, M2P_MESH_MAGIC, fp) && rStr(f, texName, 256);
    uint32_t nVars = 0;
    ok = ok && rU32(f, nVars) && nVars >= 1 && nVars <= 64;
    if (!ok) { fclose(f); return false; }
    vars.clear();
    vars.resize(nVars);
    for (uint32_t vi = 0; vi < nVars && ok; ++vi) {
        FbxMeshVarResult& v = vars[vi];
        uint32_t nv = 0;
        ok = rU32(f, nv) && nv >= 1 && nv <= (1u << 20);
        if (!ok) break;
        v.verts.resize(nv);
        if (nv > 0 && fread(v.verts.data(), sizeof(MeshVertex), nv, f) != nv) {
            ok = false;
            break;
        }
        ok = rF32(f, v.tailZ) && rF32(f, v.pectZ0) && rF32(f, v.pectZ1) &&
             rF32(f, v.pectX) && rF32(f, v.bodyHalfW);
        uint8_t uvRaw = 0;
        ok = ok && fread(&uvRaw, 1, 1, f) == 1;
        v.uvRaw = uvRaw != 0;
        uint32_t np = 0;
        ok = ok && rU32(f, np) && np <= 4096;
        if (ok) {
            v.parts.resize(np);
            for (uint32_t pi = 0; pi < np && ok; ++pi) {
                FbxMeshVarResult::PartSpan& p = v.parts[pi];
                ok = rStr(f, p.name, 256);
                uint32_t st = 0, ct = 0;
                ok = ok && rU32(f, st) && rU32(f, ct);
                p.start = (int)st;
                p.count = (int)ct;
                for (int i = 0; i < 3 && ok; ++i) ok = rF32(f, p.bmin[i]);
                for (int i = 0; i < 3 && ok; ++i) ok = rF32(f, p.bmax[i]);
                for (int i = 0; i < 2 && ok; ++i) ok = rF32(f, p.uvmin[i]);
                for (int i = 0; i < 2 && ok; ++i) ok = rF32(f, p.uvmax[i]);
            }
        }
    }
    fclose(f);
    if (!ok) { vars.clear(); return false; }
    return true;
}

// ── 贴图存取 ───────────────────────────────────────────────────────────────
bool m2pSaveTex(const std::string& fp, const M2pTexData& t) {
    std::string dir = cacheDir(true);
    if (dir.empty() || t.w <= 0 || t.h <= 0 || t.rgba.empty()) return false;
    std::string path = dir + "\\" + fp + ".tex";
    FILE* f = fcc::fileOpen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = wHead(f, M2P_TEX_MAGIC, fp) && wStr(f, t.name) &&
              wU32(f, (uint32_t)t.w) && wU32(f, (uint32_t)t.h) &&
              fwrite(t.rgba.data(), 4, t.rgba.size(), f) == t.rgba.size();
    fclose(f);
    if (!ok) { remove(path.c_str()); return false; }
    evictIfNeeded();
    return true;
}

bool m2pLoadTex(const std::string& fp, M2pTexData& t) {
    std::string dir = cacheDir(false);
    if (dir.empty()) return false;
    FILE* f = fcc::fileOpen((dir + "\\" + fp + ".tex").c_str(), "rb");
    if (!f) return false;
    bool ok = rHead(f, M2P_TEX_MAGIC, fp) && rStr(f, t.name, 256);
    uint32_t w = 0, h = 0;
    ok = ok && rU32(f, w) && rU32(f, h) && w >= 1 && w <= 16384 && h >= 1 &&
         h <= 16384;
    if (!ok) { fclose(f); return false; }
    t.w = (int)w;
    t.h = (int)h;
    size_t n = (size_t)w * h;
    t.rgba.resize(n);
    ok = fread(t.rgba.data(), 4, n, f) == n;
    fclose(f);
    if (!ok) { t.rgba.clear(); return false; }
    return true;
}

} // namespace particles
