#include "cache_paths.h"
#include "str_convert.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "self_installer.h"
#endif

#include <filesystem>
#include <mutex>

namespace fs = std::filesystem;

static void normSlash(std::string& s) {
    for (char& c : s)
        if (c == '\\') c = '/';
    while (s.size() > 1 && s.back() == '/') s.pop_back();
}

std::string fccExeDir() {
#ifdef _WIN32
    wchar_t wexe[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, wexe, MAX_PATH * 4);
    if (n == 0 || n >= MAX_PATH * 4) return std::string();
    std::wstring ws(wexe);
    size_t pos = ws.find_last_of(L'\\');
    if (pos == std::wstring::npos) return std::string();
    std::string out = fcc::wideToUtf8(ws.substr(0, pos));
    normSlash(out);
    return out;
#else
    return ".";
#endif
}

static bool cacheLooksWarm(const fs::path& p) {
    std::error_code ec;
    return fs::exists(p / "shader_lkg", ec) ||
           fs::exists(p / "particle_atlas.cache", ec) ||
           fs::exists(p / "shader_cache", ec);
}

std::string fccCacheDir() {
    static std::string cached;
    static std::once_flag once;
    std::call_once(once, [] {
#ifdef _WIN32
        if (selfinst::isInstallerMode()) {
            std::string hooked = selfinst::hookCacheDir();
            if (!hooked.empty()) {
                cached = hooked;
                normSlash(cached);
                return;
            }
        }
#endif
        cached = fccExeDir() + "/.cache";
        normSlash(cached);
    });
    return cached;
}

void fccEnsureCacheDir() {
    std::string d = fccCacheDir();
    if (d.empty()) return;
    std::error_code ec;
    fs::create_directories(fcc::utf8ToPath(d), ec);
}

void fccEnsureHiddenDir(const fs::path& dir) {
    if (dir.empty()) return;
    std::error_code ec;
    fs::create_directories(dir, ec);
#ifdef _WIN32
    DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) &&
        !(attrs & FILE_ATTRIBUTE_HIDDEN))
        SetFileAttributesW(dir.c_str(), attrs | FILE_ATTRIBUTE_HIDDEN);
#endif
}
