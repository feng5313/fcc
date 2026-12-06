// ============================================================================
// fcc — 桌面背景实现
// ============================================================================
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "crt_safe.h"
#include "desktop_wallpaper.h"
#include "config.h"
#include "viewer.h"
#include "media_api.h"
#include "platform_win32.h"
#include "input_handler.h"
#include "settings_ui.h"
#include "video_control_panel.h"
#include "music_control_panel.h"
#include "renderer.h"
#include "curve.h"
#include "keybind_system.h"
#include "particle/particle_ui.h"
#include "softbody_render.h"
#include "log.h"
#include "i18n.h"

#include <windows.h>
#include <shlobj.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <cstring>
#include <cstdio>

#include "image_save.h"
#include "stb_image.h"
#include "vendored_stb_write.h"
#include "curve.h"             // 线框数据判定 (#2334 系统壁纸模式)
#include "weather_system.h"    // weather::params() (#2334 天气数据判定)
#include "adaptive_quality.h"  // aq::effectsDisabled/fastRenderBypass (#2334)

#include <algorithm>
#include <cmath>
#include <dwmapi.h>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "dwmapi.lib")

namespace fs = std::filesystem;

// 出厂 fcc.jpg 数据（plugin_host.cpp vfs 读 res/fcc.jpg / 包内同路径）
namespace fcc_embedded {
    const unsigned char* jpgData();
    size_t jpgSize();
}

extern FccConfig g_config;
extern HWND g_hwnd;

// Window property — killExistingInstance / killMusicInstances 跳过此标记
static constexpr wchar_t kDesktopProp[] = L"fcc_desktop_mode";
static constexpr wchar_t kRunValueName[] = L"fcc_desktop_wallpaper";

static bool s_active = false;
static HWND s_workerw = nullptr;
static LONG_PTR s_savedExStyle = 0;
static bool s_haveSavedExStyle = false;

// fcc 自身设壁纸时置 true，防止 WM_SETTINGCHANGE 触发误判
static bool s_selfSettingWallpaper = false;
// 外部修改标志：WndProc 检测到 SPI_SETDESKWALLPAPER 且非自身触发时置 true
static bool s_externalWallpaperChange = false;
// 当前桌面模式的适应模式
static DesktopWallpaperFitMode s_currentMode = DesktopWallpaperFitMode::Fit;

// ---------------------------------------------------------------------------
// UTF-8 helpers：由 str_convert.h 提供
// ---------------------------------------------------------------------------
#include "str_convert.h"
#include "platform_time.h"
using namespace fcc;

static std::string exeDirUtf8() {
  wchar_t buf[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, buf, MAX_PATH);
  std::wstring w(buf);
  size_t slash = w.find_last_of(L"\\/");
  if (slash != std::wstring::npos) w.resize(slash);
  return wideToUtf8(w);
}

static std::wstring exePathW() {
  wchar_t buf[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, buf, MAX_PATH);
  return buf;
}

// 统一 wallpaper 目录: exe\.wallpaper
static std::string wallpaperCacheDir() {
  return exeDirUtf8() + "\\.wallpaper";
}

// 确保 wallpaper 目录存在 (递归创建)
static void ensureWallpaperCacheDir() {
  std::string dir = wallpaperCacheDir();
  std::wstring wdir = utf8ToWide(dir);
  fs::create_directories(fs::path(wdir), std::error_code{});
}

static std::string wallpaperCachePath() {
  return wallpaperCacheDir() + "\\desktop_wallpaper.jpg";
}

static std::string previousWallpaperMetaPath() {
  return wallpaperCacheDir() + "\\desktop_wallpaper_prev.meta";
}

static std::wstring previousWallpaperBackupPathFromSrc(const std::wstring& src) {
  std::wstring ext = L".bin";
  size_t dot = src.find_last_of(L'.');
  if (dot != std::wstring::npos && dot + 1 < src.size())
    ext = src.substr(dot);
  return utf8ToWide(wallpaperCacheDir() + "\\desktop_wallpaper_prev_img") + ext;
}

static std::string desktopPidPath() {
  return wallpaperCacheDir() + "\\desktop_wallpaper.pid";
}

static void writeDesktopPid() {
  ensureWallpaperCacheDir();
  FILE* fp = fcc::wfopen(utf8ToWide(desktopPidPath()).c_str(), L"wb");
  if (!fp) return;
  char buf[32];
  int n = snprintf(buf, sizeof(buf), "%lu", (unsigned long)GetCurrentProcessId());
  fwrite(buf, 1, n, fp);
  fclose(fp);
}

static void clearDesktopPid() {
  std::error_code ec;
  fs::remove(fs::path(utf8ToWide(desktopPidPath())), ec);
}

/// 将内嵌 fcc.jpg 写为持久文件（cache 目录下），返回 UTF-8 路径。
/// 用于无参数启动时设桌面背景 — 重启后可用真实文件路径恢复。
static std::string ensureEmbeddedWallpaperFile() {
  ensureWallpaperCacheDir();
  std::string dst = wallpaperCacheDir() + "\\desktop_wallpaper_embedded.jpg";
  const unsigned char* data = fcc_embedded::jpgData();
  size_t sz = fcc_embedded::jpgSize();
  if (!data || sz == 0) return {};
  FILE* fp = fcc::wfopen(utf8ToWide(dst).c_str(), L"wb");
  if (!fp) return {};
  fwrite(data, 1, sz, fp);
  fclose(fp);
  return dst;
}

static DWORD readDesktopPid() {
  FILE* fp = fcc::wfopen(utf8ToWide(desktopPidPath()).c_str(), L"rb");
  if (!fp) return 0;
  char buf[32] = {};
  fread(buf, 1, sizeof(buf) - 1, fp);
  fclose(fp);
  return (DWORD)strtoul(buf, nullptr, 10);
}

/// 目标 PID 是否为存活的桌面背景进程（WorkerW 子窗口时 FindWindow 找不到）
bool desktopWallpaperIsProtectedPid(unsigned long pid) {
  DWORD dpid = (DWORD)pid;
  if (dpid == 0) return false;
  DWORD saved = readDesktopPid();
  if (saved != dpid) return false;
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, dpid);
  if (!h) {
    clearDesktopPid();
    return false;
  }
  DWORD exitCode = 0;
  bool alive = GetExitCodeProcess(h, &exitCode) && exitCode == STILL_ACTIVE;
  CloseHandle(h);
  if (!alive) {
    clearDesktopPid();
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Config persistence (via g_config + settingsSave)
// ---------------------------------------------------------------------------
bool desktopWallpaperConfigEnabled() { return g_config.desktopWallpaperEnabled; }

std::string desktopWallpaperRestorePath() { return g_config.desktopWallpaperPath; }

bool desktopWallpaperIsActive() { return s_active; }

bool desktopWallpaperConsumeExternalChange() {
  if (!s_active) return false;
  if (s_externalWallpaperChange) {
    s_externalWallpaperChange = false;
    return true;
  }
  return false;
}

void desktopWallpaperNotifySettingChange(unsigned int wParam) {
  if (!s_active) return;
  if (wParam != SPI_SETDESKWALLPAPER) return;
  if (s_selfSettingWallpaper) return; // fcc 自身触发，忽略
  s_externalWallpaperChange = true;
  dbgPrint("[desktop] external wallpaper change detected\n");
}

static void persistConfig(bool enabled, const std::string& mediaPath,
                          int mode = 0) {
  g_config.desktopWallpaperEnabled = enabled;
  g_config.desktopWallpaperPath = enabled ? mediaPath : std::string();
  g_config.desktopWallpaperMode = enabled ? mode : 0;
  if (enabled) {
    // 保存当前 viewer 变换参数（Clone 模式恢复用）
    g_config.desktopWallpaperScale = g_viewer.scale;
    g_config.desktopWallpaperOffsetX = g_viewer.offsetX;
    g_config.desktopWallpaperOffsetY = g_viewer.offsetY;
  } else {
    g_config.desktopWallpaperScale = 1.0f;
    g_config.desktopWallpaperOffsetX = 0.0f;
    g_config.desktopWallpaperOffsetY = 0.0f;
    g_config.desktopWallpaperVolume = -1;
    g_config.desktopWallpaperPrevPath.clear();
    g_config.desktopWallpaperPrevStyle.clear();
    g_config.desktopWallpaperPrevTile.clear();
    g_config.desktopWallpaperPrevBackup.clear();
    g_config.desktopWallpaperPrevBg.clear();
  }
  // 桌面壁纸模式不走 renderer.cpp 的 settingsTick(壁纸模式无UI渲染
  // 路径上的设置窗口)，必须立即落盘
  settingsSaveNow();
}

// ---------------------------------------------------------------------------
// Autorun (HKCU Run) — 登录后恢复桌面 fcc 进程
// ---------------------------------------------------------------------------
static void setAutorun(bool enable) {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0,
                    KEY_SET_VALUE | KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
    return;
  if (enable) {
    std::wstring cmd = L"\"" + exePathW() + L"\" --desktop-wallpaper";
    RegSetValueExW(key, kRunValueName, 0, REG_SZ,
                   (const BYTE*)cmd.c_str(),
                   (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
  } else {
    RegDeleteValueW(key, kRunValueName);
  }
  RegCloseKey(key);
}

// ---------------------------------------------------------------------------
// System wallpaper (SPI) — 重启后仍保留静态壁纸；fcc 自启后再变直播
// ---------------------------------------------------------------------------

static bool pathContainsIgnoreCase(const std::wstring& path, const wchar_t* needle) {
  if (path.empty() || !needle) return false;
  std::wstring hay = path;
  std::wstring nd = needle;
  for (auto& c : hay)
    if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
  for (auto& c : nd)
    if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
  return hay.find(nd) != std::wstring::npos;
}

static bool isOurWallpaperFile(const std::wstring& path) {
  if (path.empty()) return false;
  std::wstring ours = utf8ToWide(wallpaperCachePath());
  if (_wcsicmp(path.c_str(), ours.c_str()) == 0) return true;
  // 文件名匹配（路径规范化差异）
  if (pathContainsIgnoreCase(path, L"desktop_wallpaper.jpg")) return true;
  if (pathContainsIgnoreCase(path, L"desktop_wallpaper_prev_img")) return true;
  return false;
}

/// Windows 转码缓存：设壁纸后会被覆盖成当前图，不能当“原壁纸”备份源
static bool isTranscodedWallpaperPath(const std::wstring& path) {
  return pathContainsIgnoreCase(path, L"transcodedwallpaper");
}

static std::wstring readRegWallpaperPath() {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Desktop", 0, KEY_READ,
                    &key) != ERROR_SUCCESS)
    return {};
  wchar_t regPath[MAX_PATH * 2] = {};
  DWORD typ = 0, cb = sizeof(regPath);
  LONG er = RegQueryValueExW(key, L"WallPaper", nullptr, &typ, (LPBYTE)regPath, &cb);
  RegCloseKey(key);
  if (er != ERROR_SUCCESS || !regPath[0]) return {};
  if (typ == REG_EXPAND_SZ) {
    wchar_t expanded[MAX_PATH * 2] = {};
    if (ExpandEnvironmentStringsW(regPath, expanded, MAX_PATH * 2) > 0)
      return expanded;
  }
  return regPath;
}

/// 取“启用 fcc 之前”的真实壁纸路径（排除 fcc 缓存与 TranscodedWallpaper）
static std::wstring getOriginalWallpaperPath() {
  std::wstring reg = readRegWallpaperPath();
  if (!reg.empty() && !isOurWallpaperFile(reg) && !isTranscodedWallpaperPath(reg) &&
      GetFileAttributesW(reg.c_str()) != INVALID_FILE_ATTRIBUTES)
    return reg;

  wchar_t spi[MAX_PATH * 2] = {};
  if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH * 2, spi, 0) && spi[0]) {
    std::wstring p = spi;
    if (!isOurWallpaperFile(p) && !isTranscodedWallpaperPath(p) &&
        GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES)
      return p;
  }

  // 注册表有路径但文件暂时不可读时仍返回（恢复时可能可用）
  if (!reg.empty() && !isOurWallpaperFile(reg) && !isTranscodedWallpaperPath(reg))
    return reg;
  return {};
}

static void getWallpaperStyle(std::wstring& style, std::wstring& tile) {
  style = L"10"; // Fill 默认
  tile = L"0";
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Desktop", 0, KEY_READ,
                    &key) != ERROR_SUCCESS)
    return;
  wchar_t buf[64] = {};
  DWORD typ = 0, cb = sizeof(buf);
  if (RegQueryValueExW(key, L"WallpaperStyle", nullptr, &typ, (LPBYTE)buf,
                       &cb) == ERROR_SUCCESS &&
      buf[0])
    style = buf;
  cb = sizeof(buf);
  memset(buf, 0, sizeof(buf));
  if (RegQueryValueExW(key, L"TileWallpaper", nullptr, &typ, (LPBYTE)buf,
                       &cb) == ERROR_SUCCESS &&
      buf[0])
    tile = buf;
  RegCloseKey(key);
}

static void setWallpaperStyleValues(const std::wstring& style,
                                    const std::wstring& tile) {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Desktop", 0,
                    KEY_SET_VALUE, &key) != ERROR_SUCCESS)
    return;
  RegSetValueExW(key, L"WallpaperStyle", 0, REG_SZ, (const BYTE*)style.c_str(),
                 (DWORD)((style.size() + 1) * sizeof(wchar_t)));
  RegSetValueExW(key, L"TileWallpaper", 0, REG_SZ, (const BYTE*)tile.c_str(),
                 (DWORD)((tile.size() + 1) * sizeof(wchar_t)));
  RegCloseKey(key);
}

/// 读桌面背景色（Fit/Center 不满屏时露出的颜色），格式 "R G B"
static std::wstring readDesktopBackgroundColor() {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Colors", 0, KEY_READ,
                    &key) != ERROR_SUCCESS)
    return L"0 0 0";
  wchar_t buf[64] = {};
  DWORD typ = 0, cb = sizeof(buf);
  LONG er = RegQueryValueExW(key, L"Background", nullptr, &typ, (LPBYTE)buf, &cb);
  RegCloseKey(key);
  if (er == ERROR_SUCCESS && buf[0]) return buf;
  return L"0 0 0";
}

static bool parseRgbTriple(const std::wstring& s, int& r, int& g, int& b) {
  r = g = b = 0;
  if (s.empty()) return false;
  int n = swscanf_s(s.c_str(), L"%d %d %d", &r, &g, &b);
  if (n < 3) return false;
  r = std::clamp(r, 0, 255);
  g = std::clamp(g, 0, 255);
  b = std::clamp(b, 0, 255);
  return true;
}

static void applyDesktopBackgroundColor(const std::wstring& rgb) {
  int r = 0, g = 0, b = 0;
  if (!parseRgbTriple(rgb, r, g, b)) {
    r = g = b = 0;
  }
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Colors", 0,
                    KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
    wchar_t buf[64];
    swprintf_s(buf, 64, L"%d %d %d", r, g, b);
    RegSetValueExW(key, L"Background", 0, REG_SZ, (const BYTE*)buf,
                   (DWORD)((wcslen(buf) + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
  }
  int elements[] = {COLOR_BACKGROUND, COLOR_DESKTOP};
  COLORREF colors[] = {RGB(r, g, b), RGB(r, g, b)};
  SetSysColors(2, elements, colors);
}

static void setDesktopBackgroundBlack() {
  applyDesktopBackgroundColor(L"0 0 0");
}

static bool writeWideTextFile(const std::wstring& wpath, const std::wstring& text) {
  FILE* fp = fcc::wfopen(wpath.c_str(), L"wb");
  if (!fp) return false;
  std::string u8 = wideToUtf8(text);
  fwrite(u8.data(), 1, u8.size(), fp);
  fclose(fp);
  return true;
}

static std::wstring readWideTextFile(const std::wstring& wpath) {
  FILE* fp = fcc::wfopen(wpath.c_str(), L"rb");
  if (!fp) return {};
  fseek(fp, 0, SEEK_END);
  long sz = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  if (sz <= 0) {
    fclose(fp);
    return {};
  }
  std::string u8((size_t)sz, '\0');
  fread(u8.data(), 1, (size_t)sz, fp);
  fclose(fp);
  while (!u8.empty() && (u8.back() == '\n' || u8.back() == '\r'))
    u8.pop_back();
  return utf8ToWide(u8);
}

static void clearPrevWallpaperBackupFiles() {
  WIN32_FIND_DATAW fd;
  std::wstring pattern =
      utf8ToWide(wallpaperCacheDir() + "\\desktop_wallpaper_prev_img.*");
  HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
  if (hFind == INVALID_HANDLE_VALUE) return;
  do {
    std::wstring del = utf8ToWide(wallpaperCacheDir() + "\\") + fd.cFileName;
    DeleteFileW(del.c_str());
  } while (FindNextFileW(hFind, &fd));
  FindClose(hFind);
}

static bool hasValidSavedPrevious() {
  if (g_config.desktopWallpaperPrevPath.empty() &&
      g_config.desktopWallpaperPrevBackup.empty())
    return false;
  std::wstring bak = utf8ToWide(g_config.desktopWallpaperPrevBackup);
  if (!bak.empty() && !isOurWallpaperFile(bak) && !isTranscodedWallpaperPath(bak) &&
      GetFileAttributesW(bak.c_str()) != INVALID_FILE_ATTRIBUTES)
    return true;
  std::wstring prev = utf8ToWide(g_config.desktopWallpaperPrevPath);
  if (!prev.empty() && !isOurWallpaperFile(prev) && !isTranscodedWallpaperPath(prev) &&
      GetFileAttributesW(prev.c_str()) != INVALID_FILE_ATTRIBUTES)
    return true;
  return false;
}

/// 保存启用 fcc 桌面背景之前的系统壁纸（只存一次，直到取消）
static void savePreviousWallpaper() {
  // 已有有效的非 fcc 备份则不覆盖
  if (hasValidSavedPrevious()) {
    if (g_config.desktopWallpaperPrevBg.empty()) {
      g_config.desktopWallpaperPrevBg =
          wideToUtf8(readDesktopBackgroundColor());
    }
    dbgPrint("[desktop] keep existing previous wallpaper in config\n");
    return;
  }

  // 清掉无效/被污染的旧记录（例如误存了 fcc 缓存或 TranscodedWallpaper）
  g_config.desktopWallpaperPrevPath.clear();
  g_config.desktopWallpaperPrevStyle.clear();
  g_config.desktopWallpaperPrevTile.clear();
  g_config.desktopWallpaperPrevBackup.clear();
  g_config.desktopWallpaperPrevBg.clear();

  std::wstring cur = getOriginalWallpaperPath();
  if (cur.empty()) {
    dbgPrint("[desktop] no original wallpaper path to save\n");
    // 仍保存背景色，取消时能还原
    std::wstring bg = readDesktopBackgroundColor();
    g_config.desktopWallpaperPrevBg = wideToUtf8(bg);
    return;
  }

  std::wstring bak;
  if (GetFileAttributesW(cur.c_str()) != INVALID_FILE_ATTRIBUTES) {
    clearPrevWallpaperBackupFiles();
    ensureWallpaperCacheDir();
    bak = previousWallpaperBackupPathFromSrc(cur);
    if (!CopyFileW(cur.c_str(), bak.c_str(), FALSE)) {
      dbgPrint("[desktop] backup copy failed err=%lu\n", GetLastError());
      bak.clear();
    }
  }

  std::wstring style, tile;
  getWallpaperStyle(style, tile);
  std::wstring bg = readDesktopBackgroundColor();

  g_config.desktopWallpaperPrevPath = wideToUtf8(cur);
  g_config.desktopWallpaperPrevStyle = wideToUtf8(style);
  g_config.desktopWallpaperPrevTile = wideToUtf8(tile);
  g_config.desktopWallpaperPrevBackup = wideToUtf8(bak);
  g_config.desktopWallpaperPrevBg = wideToUtf8(bg);

  std::wstring meta = cur + L"\n" + style + L"\n" + tile + L"\n" + bak + L"\n" + bg;
  writeWideTextFile(utf8ToWide(previousWallpaperMetaPath()), meta);

  dbgPrint("[desktop] saved previous wallpaper: %s style=%s bak=%s bg=%s\n",
           g_config.desktopWallpaperPrevPath.c_str(),
           g_config.desktopWallpaperPrevStyle.c_str(),
           g_config.desktopWallpaperPrevBackup.c_str(),
           g_config.desktopWallpaperPrevBg.c_str());
}

static void clearSavedPreviousWallpaper() {
  g_config.desktopWallpaperPrevPath.clear();
  g_config.desktopWallpaperPrevStyle.clear();
  g_config.desktopWallpaperPrevTile.clear();
  g_config.desktopWallpaperPrevBackup.clear();
  g_config.desktopWallpaperPrevBg.clear();
  std::error_code ec;
  fs::remove(fs::path(utf8ToWide(previousWallpaperMetaPath())), ec);
  clearPrevWallpaperBackupFiles();
  fs::remove(fs::path(utf8ToWide(wallpaperCacheDir() + "\\desktop_wallpaper_prev.txt")),
             ec);
}

static void refreshDesktopAfterWallpaperChange() {
  SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
  HWND hwnd = FindWindowW(L"Progman", nullptr);
  if (hwnd)
    SendMessageTimeoutW(hwnd, WM_SETTINGCHANGE, 0, (LPARAM)L"Environment",
                        SMTO_ABORTIFHUNG, 1000, nullptr);
}

static bool applySystemWallpaperWithStyle(const std::wstring& wpath,
                                          const std::wstring& style,
                                          const std::wstring& tile) {
  if (wpath.empty() ||
      GetFileAttributesW(wpath.c_str()) == INVALID_FILE_ATTRIBUTES)
    return false;
  // 禁止把 fcc 缓存 / 转码缓存当成“恢复目标”再设回去
  if (isOurWallpaperFile(wpath) || isTranscodedWallpaperPath(wpath)) {
    dbgPrint("[desktop] refuse to apply fcc/transcoded as restore target: %s\n",
             wideToUtf8(wpath).c_str());
    return false;
  }
  if (!style.empty())
    setWallpaperStyleValues(style, tile.empty() ? L"0" : tile);
  BOOL ok = SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, (void*)wpath.c_str(),
                                  SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
  if (!ok) {
    dbgPrint("[desktop] SPI_SETDESKWALLPAPER failed err=%lu path=%s\n",
             GetLastError(), wideToUtf8(wpath).c_str());
    return false;
  }
  refreshDesktopAfterWallpaperChange();
  return true;
}

static void restorePreviousWallpaper() {
  // 优先 config；meta 文件作回退
  std::wstring prevPath = utf8ToWide(g_config.desktopWallpaperPrevPath);
  std::wstring style = utf8ToWide(g_config.desktopWallpaperPrevStyle);
  std::wstring tile = utf8ToWide(g_config.desktopWallpaperPrevTile);
  std::wstring bakPath = utf8ToWide(g_config.desktopWallpaperPrevBackup);
  std::wstring bg = utf8ToWide(g_config.desktopWallpaperPrevBg);

  if (prevPath.empty() && bakPath.empty()) {
    std::wstring meta = readWideTextFile(utf8ToWide(previousWallpaperMetaPath()));
    if (!meta.empty()) {
      auto nextField = [](const std::wstring& s, size_t& pos) -> std::wstring {
        if (pos >= s.size()) return {};
        size_t end = s.find(L'\n', pos);
        std::wstring out = (end == std::wstring::npos) ? s.substr(pos)
                                                       : s.substr(pos, end - pos);
        pos = (end == std::wstring::npos) ? s.size() : end + 1;
        return out;
      };
      size_t pos = 0;
      prevPath = nextField(meta, pos);
      if (pos < meta.size()) style = nextField(meta, pos);
      if (pos < meta.size()) tile = nextField(meta, pos);
      if (pos < meta.size()) bakPath = nextField(meta, pos);
      if (pos < meta.size()) bg = nextField(meta, pos);
    }
  }
  if (style.empty()) style = L"10";
  if (tile.empty()) tile = L"0";

  if (bakPath.empty() || isOurWallpaperFile(bakPath) ||
      GetFileAttributesW(bakPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
    WIN32_FIND_DATAW fd;
    std::wstring pattern =
        utf8ToWide(wallpaperCacheDir() + "\\desktop_wallpaper_prev_img.*");
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
      std::wstring cand = utf8ToWide(wallpaperCacheDir() + "\\") + fd.cFileName;
      if (!isOurWallpaperFile(cand))
        bakPath = cand;
      FindClose(hFind);
    }
  }

  std::wstring restorePath;
  if (!bakPath.empty() && !isOurWallpaperFile(bakPath) &&
      !isTranscodedWallpaperPath(bakPath) &&
      GetFileAttributesW(bakPath.c_str()) != INVALID_FILE_ATTRIBUTES)
    restorePath = bakPath;
  else if (!prevPath.empty() && !isOurWallpaperFile(prevPath) &&
           !isTranscodedWallpaperPath(prevPath) &&
           GetFileAttributesW(prevPath.c_str()) != INVALID_FILE_ATTRIBUTES)
    restorePath = prevPath;

  if (!restorePath.empty()) {
    bool ok = applySystemWallpaperWithStyle(restorePath, style, tile);
    dbgPrint("[desktop] restore wallpaper %s ok=%d\n",
             wideToUtf8(restorePath).c_str(), (int)ok);
  } else {
    dbgPrint("[desktop] no valid non-fcc wallpaper to restore — refresh only\n");
    refreshDesktopAfterWallpaperChange();
  }

  if (!bg.empty())
    applyDesktopBackgroundColor(bg);

  clearSavedPreviousWallpaper();
}

static void setWallpaperStyleFit() {
  setWallpaperStyleValues(L"6", L"0");
}

static bool applySystemWallpaper(const std::wstring& wpath,
                                DesktopWallpaperFitMode mode) {
  // 设置 fcc 静态壁纸允许用我们的 cache 文件
  if (wpath.empty() ||
      GetFileAttributesW(wpath.c_str()) == INVALID_FILE_ATTRIBUTES)
    return false;
  if (mode == DesktopWallpaperFitMode::Fit) {
    setWallpaperStyleFit();
    setDesktopBackgroundBlack(); // Fit 不满屏时露出黑色
  } else if (mode == DesktopWallpaperFitMode::Clone) {
    // Clone: 静态壁纸仅作后备（WorkerW 实时画面才是主体），居中即可
    setWallpaperStyleValues(L"0", L"0"); // Center
    setDesktopBackgroundBlack();
  } else {
    // Stretch: WallpaperStyle=2, Tile=0
    setWallpaperStyleValues(L"2", L"0");
  }
  s_selfSettingWallpaper = true;
  BOOL ok = SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, (void*)wpath.c_str(),
                                  SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
  s_selfSettingWallpaper = false;
  if (!ok) {
    dbgPrint("[desktop] SPI_SETDESKWALLPAPER failed err=%lu\n", GetLastError());
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Export current media → wallpaper jpg
// ---------------------------------------------------------------------------
static void stbiFileCb(void* ctx, void* data, int size) {
  fwrite(data, 1, size, (FILE*)ctx);
}

static bool writeRgbJpg(const std::wstring& wpath, const uint8_t* rgba, int w,
                        int h) {
  FILE* fp = fcc::wfopen(wpath.c_str(), L"wb");
  if (!fp) return false;
  int ok = stbi_write_jpg_to_func(stbiFileCb, fp, w, h, 4, rgba, 95);
  fclose(fp);
  return ok != 0;
}

/// 将图片 Fit 到虚拟桌面尺寸，两侧/上下填黑，避免系统壁纸露出非黑色桌面色
static bool writeLetterboxedWallpaperJpg(const std::wstring& wpath,
                                         const uint8_t* rgba, int w, int h) {
  if (!rgba || w <= 0 || h <= 0) return false;
  int sw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  int sh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  if (sw <= 0) sw = GetSystemMetrics(SM_CXSCREEN);
  if (sh <= 0) sh = GetSystemMetrics(SM_CYSCREEN);
  if (sw <= 0 || sh <= 0)
    return writeRgbJpg(wpath, rgba, w, h);

  float scale = std::min((float)sw / (float)w, (float)sh / (float)h);
  int dw = std::max(1, (int)std::lround(w * scale));
  int dh = std::max(1, (int)std::lround(h * scale));
  if (dw > sw) dw = sw;
  if (dh > sh) dh = sh;
  int ox = (sw - dw) / 2;
  int oy = (sh - dh) / 2;

  std::vector<uint8_t> canvas((size_t)sw * (size_t)sh * 4, 0);
  for (size_t i = 3; i < canvas.size(); i += 4)
    canvas[i] = 255;

  for (int y = 0; y < dh; ++y) {
    int sy = (int)(((int64_t)y * h) / dh);
    if (sy >= h) sy = h - 1;
    for (int x = 0; x < dw; ++x) {
      int sx = (int)(((int64_t)x * w) / dw);
      if (sx >= w) sx = w - 1;
      const uint8_t* s = rgba + ((size_t)sy * (size_t)w + (size_t)sx) * 4;
      uint8_t* d =
          canvas.data() +
          ((size_t)(oy + y) * (size_t)sw + (size_t)(ox + x)) * 4;
      d[0] = s[0];
      d[1] = s[1];
      d[2] = s[2];
      d[3] = 255;
    }
  }
  return writeRgbJpg(wpath, canvas.data(), sw, sh);
}
/// 将 RGBA 像素拉伸到虚拟桌面尺寸（Stretch 模式，无 letterbox）
static bool writeStretchedWallpaperJpg(const std::wstring& wpath,
                                       const uint8_t* rgba, int w, int h) {
  if (!rgba || w <= 0 || h <= 0) return false;
  int sw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  int sh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  if (sw <= 0) sw = GetSystemMetrics(SM_CXSCREEN);
  if (sh <= 0) sh = GetSystemMetrics(SM_CYSCREEN);
  if (sw <= 0 || sh <= 0)
    return writeRgbJpg(wpath, rgba, w, h);

  std::vector<uint8_t> canvas((size_t)sw * (size_t)sh * 4, 0);
  for (size_t i = 3; i < canvas.size(); i += 4)
    canvas[i] = 255;

  for (int y = 0; y < sh; ++y) {
    int sy = (int)(((int64_t)y * h) / sh);
    if (sy >= h) sy = h - 1;
    for (int x = 0; x < sw; ++x) {
      int sx = (int)(((int64_t)x * w) / sw);
      if (sx >= w) sx = w - 1;
      const uint8_t* s = rgba + ((size_t)sy * (size_t)w + (size_t)sx) * 4;
      uint8_t* d = canvas.data() + ((size_t)y * (size_t)sw + (size_t)x) * 4;
      d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255;
    }
  }
  return writeRgbJpg(wpath, canvas.data(), sw, sh);
}

/// 根据适应模式选择写入方式
static bool writeWallpaperJpg(const std::wstring& wpath,
                              const uint8_t* rgba, int w, int h,
                              DesktopWallpaperFitMode mode) {
  if (mode == DesktopWallpaperFitMode::Stretch)
    return writeStretchedWallpaperJpg(wpath, rgba, w, h);
  return writeLetterboxedWallpaperJpg(wpath, rgba, w, h);
}


static bool endsWithIgnoreCase(const std::string& s, const char* suf) {
  size_t n = strlen(suf);
  if (s.size() < n) return false;
  for (size_t i = 0; i < n; ++i) {
    char a = s[s.size() - n + i];
    char b = suf[i];
    if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
    if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
    if (a != b) return false;
  }
  return true;
}

static bool isImageExtUsableAsWallpaper(const std::string& path) {
  return endsWithIgnoreCase(path, ".jpg") || endsWithIgnoreCase(path, ".jpeg") ||
         endsWithIgnoreCase(path, ".bmp") || endsWithIgnoreCase(path, ".png");
}

static bool copyFileToWallpaperCache(const std::string& srcUtf8,
                                     std::wstring& outWpath,
                                     DesktopWallpaperFitMode mode) {
  std::wstring src = utf8ToWide(srcUtf8);
  ensureWallpaperCacheDir();
  outWpath = utf8ToWide(wallpaperCachePath());

  // 解码后根据模式 letterbox/stretch，保证静态壁纸与 fcc 实时画面一致
  FILE* fp = fcc::wfopen(src.c_str(), L"rb");
  if (fp) {
    int w = 0, h = 0, ch = 0;
    unsigned char* px = stbi_load_from_file(fp, &w, &h, &ch, 4);
    fclose(fp);
    if (px && w > 0 && h > 0) {
      bool ok = writeWallpaperJpg(outWpath, px, w, h, mode);
      stbi_image_free(px);
      if (ok) return true;
    } else if (px) {
      stbi_image_free(px);
    }
  }

  if (!CopyFileW(src.c_str(), outWpath.c_str(), FALSE)) {
    if (_wcsicmp(src.c_str(), outWpath.c_str()) == 0) return true;
    if (isImageExtUsableAsWallpaper(srcUtf8)) {
      outWpath = src;
      return true;
    }
    dbgPrint("[desktop] CopyFile failed err=%lu\n", GetLastError());
    return false;
  }
  return true;
}


static bool exportCurrentToWallpaperFile(std::wstring& outWpath,
                                         DesktopWallpaperFitMode mode) {
  auto& v = g_viewer;
  outWpath = utf8ToWide(wallpaperCachePath());

  // 音乐：优先封面源文件，否则像素导出
  if (v.isMusic) {
    std::string coverSrc = media::musicCoverSourcePath();
    if (!coverSrc.empty() && coverSrc.find("embedded://") != 0 &&
        coverSrc.find('#') == std::string::npos &&
        isImageExtUsableAsWallpaper(coverSrc)) {
      return copyFileToWallpaperCache(coverSrc, outWpath, mode);
    }
    const uint8_t* px = nullptr;
    int cw = 0, ch = 0;
    if (media::musicCoverGetPixels(&px, &cw, &ch) && px && cw > 0 && ch > 0) {
      return writeWallpaperJpg(outWpath, px, cw, ch, mode);
    }
    dbgPrint("[desktop] music cover export failed\n");
    return false;
  }

  // 视频 / GIF：优先用渲染器缓存的最后一帧（暂停/菜单时 renderToSW 常失败）
  if (v.isVideo || v.isAnimatedGif) {
    const uint8_t* cached = nullptr;
    int cw = 0, ch = 0;
    if (getLastVideoSWFrame(&cached, &cw, &ch) && cached && cw > 0 && ch > 0) {
      if (writeWallpaperJpg(outWpath, cached, cw, ch, mode))
        return true;
    }
    if (!media::available()) {
      dbgPrint("[desktop] video export: media unavailable\n");
      return false;
    }
    // GPU interop 模式渲染器 SW 缓存恒空且 renderToSW 无 SW 像素可拷，
    // copyLatestSW 内部按需回读画目标帧（截帧/设为封面同路径）
    {
      std::vector<uint8_t> pixels;
      int lw = 0, lh = 0;
      if (media::copyLatestSW(pixels, lw, lh) && lw > 0 && lh > 0 &&
          writeWallpaperJpg(outWpath, pixels.data(), lw, lh, mode))
        return true;
    }
    int fw = media::frameW();
    int fh = media::frameH();
    // 与渲染器封顶分辨率对齐：先试缓存尺寸，再试原始帧尺寸
    if (cw > 0 && ch > 0) {
      std::vector<uint8_t> pixels((size_t)cw * ch * 4);
      if (media::renderToSW(pixels.data(), cw, ch) &&
          writeWallpaperJpg(outWpath, pixels.data(), cw, ch, mode))
        return true;
    }
    if (fw > 0 && fh > 0) {
      std::vector<uint8_t> pixels((size_t)fw * fh * 4);
      if (media::renderToSW(pixels.data(), fw, fh) &&
          writeWallpaperJpg(outWpath, pixels.data(), fw, fh, mode))
        return true;
    }
    dbgPrint("[desktop] video frame export failed (cached=%dx%d frame=%dx%d)\n",
             cw, ch, fw, fh);
    return false;
  }

  // 静态图片
  std::string src = v.images.source(v.images.currentIndex());
  if (src.empty()) src = v.currentSource;

  // 内嵌图片 (embedded://fcc.jpg)：从内存解码并写入壁纸缓存
  if (src.find("embedded://") == 0) {
    const unsigned char* data = fcc_embedded::jpgData();
    size_t sz = fcc_embedded::jpgSize();
    if (data && sz > 0) {
      int w = 0, h = 0, ch = 0;
      unsigned char* px = stbi_load_from_memory(data, (int)sz, &w, &h, &ch, 4);
      if (px && w > 0 && h > 0) {
        bool ok = writeWallpaperJpg(outWpath, px, w, h, mode);
        stbi_image_free(px);
        if (ok) return true;
      } else if (px) {
        stbi_image_free(px);
      }
    }
    dbgPrint("[desktop] embedded image export failed\n");
    return false;
  }

  if (src.empty() || src.find('#') != std::string::npos) {
    dbgPrint("[desktop] unsupported image source: %s\n", src.c_str());
    return false;
  }
  if (isImageExtUsableAsWallpaper(src)) {
    return copyFileToWallpaperCache(src, outWpath, mode);
  }
  // 其他格式：用 convertImage 转 jpg，再黑底 letterbox
  std::string dst = wallpaperCachePath();
  if (convertImage(src, dst, 95)) {
    return copyFileToWallpaperCache(dst, outWpath, mode);
  }
  return false;
}

// ---------------------------------------------------------------------------
// WorkerW attach — 使 fcc 窗口画在桌面图标下层
// ---------------------------------------------------------------------------
static BOOL CALLBACK enumFindWorkerW(HWND hwnd, LPARAM lParam) {
  HWND shell = FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr);
  if (shell) {
    HWND* out = (HWND*)lParam;
    // WorkerW immediately after the one hosting DefView
    *out = FindWindowExW(nullptr, hwnd, L"WorkerW", nullptr);
  }
  return TRUE;
}

static HWND findDesktopWorkerW() {
  HWND progman = FindWindowW(L"Progman", nullptr);
  if (!progman) return nullptr;
  // Spawn WorkerW
  SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, nullptr);

  HWND workerw = nullptr;
  EnumWindows(enumFindWorkerW, (LPARAM)&workerw);
  if (!workerw) {
    // Fallback: child WorkerW of Progman
    workerw = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
  }
  return workerw;
}

static void fitImageToScreen(DesktopWallpaperFitMode mode = DesktopWallpaperFitMode::Fit) {
  auto& v = g_viewer;
  if (v.currentNaturalW <= 0 || v.currentNaturalH <= 0) return;

  // Clone: 完全保留用户自定义的缩放/偏移/旋转
  // 进程重启后从 config 恢复（进程内运行时保持当前值不变）
  if (mode == DesktopWallpaperFitMode::Clone) {
    // 仅在值看起来像默认值时从 config 恢复（首次启动/重启恢复时）
    // 运行中用户实时调整不会触发 fitImageToScreen(Clone)，所以直接恢复是安全的
    v.scale = g_config.desktopWallpaperScale > 0.01f
                  ? g_config.desktopWallpaperScale : 1.0f;
    v.targetScale = v.scale;
    v.offsetX = g_config.desktopWallpaperOffsetX;
    v.offsetY = g_config.desktopWallpaperOffsetY;
    v.targetOffsetX = v.offsetX;
    v.targetOffsetY = v.offsetY;
    v.needsUpdate = true;
    return;
  }

  v.videoFullscreen = true;
  v.displayMode = 1;
  v.scale = 1.0f;
  v.targetScale = 1.0f;
  v.offsetY = 0;

  if (mode == DesktopWallpaperFitMode::Stretch) {
    // 拉伸：图片填满整个屏幕，忽略宽高比
    v.baseW = v.screenW;
    v.baseH = v.screenH;
    v.offsetX = 0;
    v.offsetY = 0;
  } else {
    // 适应：保持宽高比
    float fbw = 0, fbh = 0;
    v.computeFullscreenSize(fbw, fbh);
    if (fbw > 0) {
      v.baseW = fbw;
      v.baseH = fbh;
      float dispW = v.isRotated90() ? fbh : fbw;
      v.offsetX = (dispW >= v.screenW * 0.8f) ? 0 : v.offsetX;
    }
  }
  v.needsUpdate = true;
}

static void markDesktopProp(bool on) {
  if (!g_hwnd) return;
  if (on)
    SetPropW(g_hwnd, kDesktopProp, (HANDLE)1);
  else
    RemovePropW(g_hwnd, kDesktopProp);
}

void desktopWallpaperApplyWindow() {
  if (!s_active || !g_hwnd) return;

  markDesktopProp(true);

  // 关闭所有弹出窗口、预览条、退出线框编辑模式
  closeSettings();
  closePhysicsParams();
  closeCurvePhysicsParams();
  closeAssocPrompt();
  g_contextMenuTriggered = false;
  g_contextMenuOnCtrlPt = false;
  forceHideVideoControlPanel();
  forceHideMusicControlPanel();
  // 退出线框编辑模式（保留水波等鼠标交互特效）
  if (g_overlay.visible) {
    g_overlay.visible = false;
    g_overlay.resetInteraction();
  }
  // 关闭插件全屏 UI（预览条等）
  if (g_viewer.pluginFullscreenUI) {
    keybinds().executePluginAction("explorer_close");
    g_viewer.pluginFullscreenUI = false;
  }
  // 关闭粒子UI面板（仅关闭面板，不影响特效运行）
  if (particles::g_particleUI && particles::g_particleUI->isPanelOpen())
    particles::g_particleUI->toggleUI();
  // 关闭性能面板
  setPerfPanelVisible(false);
  // 关闭声浪面板
  g_config.airwavePanelOpen = false;

  // 登录恢复时再次应用缓存壁纸（确保系统壁纸仍在）
  {
    std::wstring cache = utf8ToWide(wallpaperCachePath());
    if (GetFileAttributesW(cache.c_str()) != INVALID_FILE_ATTRIBUTES)
      applySystemWallpaper(cache, s_currentMode);
  }

  // 去掉 TOPMOST，避免盖住任务栏/其他窗口；保留分层风格
  if (!s_haveSavedExStyle) {
    s_savedExStyle = GetWindowLongPtrW(g_hwnd, GWL_EXSTYLE);
    s_haveSavedExStyle = true;
  }
  LONG_PTR ex = GetWindowLongPtrW(g_hwnd, GWL_EXSTYLE);
  ex &= ~WS_EX_TOPMOST;
  ex |= WS_EX_TOOLWINDOW; // 不进任务栏（桌面背景进程）
  SetWindowLongPtrW(g_hwnd, GWL_EXSTYLE, ex);

  s_workerw = findDesktopWorkerW();
  if (s_workerw) {
    SetParent(g_hwnd, s_workerw);
    dbgPrint("[desktop] attached to WorkerW=%p\n", (void*)s_workerw);
  } else {
    dbgPrint("[desktop] WorkerW not found, using HWND_BOTTOM\n");
  }

  int sw = GetSystemMetrics(SM_CXSCREEN);
  int sh = GetSystemMetrics(SM_CYSCREEN);
  SetWindowPos(g_hwnd, HWND_BOTTOM, 0, 0, sw, sh,
               SWP_NOACTIVATE | SWP_SHOWWINDOW);

  // 驻留：区域外透传，且受 kill 保护（桌面 prop 额外保护）
  applyResidentMode(true);
  fitImageToScreen(s_currentMode);
}

static void detachDesktopWindow() {
  if (!g_hwnd) return;
  if (s_workerw) {
    SetParent(g_hwnd, nullptr);
    s_workerw = nullptr;
  }
  if (s_haveSavedExStyle) {
    SetWindowLongPtrW(g_hwnd, GWL_EXSTYLE, s_savedExStyle);
    s_haveSavedExStyle = false;
  }
  // 统一入口恢复 z-order（此时 s_active 已置 false，不会被壁纸守卫跳过）
  applyAlwaysOnTop();
  markDesktopProp(false);
}

// ---------------------------------------------------------------------------
// Kill other desktop-mode instances before taking over
// ---------------------------------------------------------------------------
static void killOtherDesktopInstances() {
  DWORD myPid = GetCurrentProcessId();
  // PID 文件：即使对方已挂到 WorkerW 也能找到
  DWORD other = readDesktopPid();
  if (other && other != myPid) {
    HANDLE hProc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, other);
    if (hProc) {
      TerminateProcess(hProc, 0);
      WaitForSingleObject(hProc, 2000);
      CloseHandle(hProc);
      dbgPrint("[desktop] killed previous desktop PID=%lu (pid file)\n", other);
    }
  }
  HWND hw = nullptr;
  while ((hw = FindWindowExW(nullptr, hw, L"fccWindow", nullptr)) != nullptr) {
    DWORD wndPid = 0;
    GetWindowThreadProcessId(hw, &wndPid);
    if (wndPid == myPid || wndPid == 0) continue;
    if (!GetPropW(hw, kDesktopProp)) continue;
    HANDLE hProc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, wndPid);
    if (hProc) {
      TerminateProcess(hProc, 0);
      WaitForSingleObject(hProc, 2000);
      CloseHandle(hProc);
      dbgPrint("[desktop] killed previous desktop instance PID=%lu\n", wndPid);
    }
  }
}

// ---------------------------------------------------------------------------
// 应用窗口覆盖率检测 (#2334) — 桌面壁纸模式帧率分档/跳渲染
//   EnumWindows 枚举顶层窗口网格光栅化主屏求覆盖面积；排除本进程窗口、
//   Progman/WorkerW/SHELLDLL_DefView（桌面本体）与不可见/最小化/cloaked 窗口。
//   仅窗口属性查询（无跨进程消息），轮询缓存≥1s 主线程安全。
// ---------------------------------------------------------------------------
namespace {

constexpr int kCovGridW = 48;   // 网格 48×27（阈值50/75%，±2%精度足够）
constexpr int kCovGridH = 27;
constexpr double kCovPollSec = 1.0;

struct CovCtx {
  std::vector<uint8_t>* cells;
  int sw, sh;
  int counted;       // 本次计入的窗口数(诊断)
  int skippedCp;     // 跳过: cloaked/ghost(诊断)
};

double g_covLastPoll = -1e9;
double g_covRatio = 0.0;  // 覆盖率 0..1（缓存）
double g_covOverride = -1.0;  // ≥0=注入模拟覆盖率(测试/调试, env desktop.coverageOverride)
int g_covTier = 0;        // 分档粘滞状态 0=无 1=20fps 2=10fps
int g_covFull = 0;        // 全遮蔽粘滞状态（跳渲染）

BOOL CALLBACK covEnumProc(HWND hwnd, LPARAM lParam) {
  auto* ctx = reinterpret_cast<CovCtx*>(lParam);
  if (hwnd == g_hwnd) return TRUE;
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == GetCurrentProcessId()) return TRUE;
  if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
  DWORD cloaked = 0;
  if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                      sizeof(cloaked))) &&
      cloaked) {
    ctx->skippedCp++;
    return TRUE;  // DWM 隐藏（最小化/其他虚拟桌面）不遮挡
  }
  wchar_t cls[64] = {};
  GetClassNameW(hwnd, cls, 64);
  if (!_wcsicmp(cls, L"Progman") || !_wcsicmp(cls, L"WorkerW") ||
      !_wcsicmp(cls, L"SHELLDLL_DefView"))
    return TRUE;  // 桌面 shell 本体不算应用窗口
  RECT rc{};
  if (!GetWindowRect(hwnd, &rc)) return TRUE;
  // 与主屏（壁纸窗口所在屏）求交 → 光栅化进网格
  int x0 = std::max<long>(rc.left, 0), x1 = std::min<long>(rc.right, ctx->sw);
  int y0 = std::max<long>(rc.top, 0), y1 = std::min<long>(rc.bottom, ctx->sh);
  if (x0 >= x1 || y0 >= y1) return TRUE;
  // 过滤幽灵窗口(PseudoConsoleWindow/Thumbnail/占位壳等零可见面积窗口):
  // 可见屏幕面积不足 1 格(主屏 3840×2160 单格≈35K px)不计覆盖
  const long long cellPx =
      ((long long)ctx->sw / kCovGridW) * ((long long)ctx->sh / kCovGridH);
  if (((long long)(x1 - x0) * (y1 - y0)) < std::max<long long>(cellPx, 4096)) {
    ctx->skippedCp++;
    return TRUE;
  }
  int c0 = (int)((int64_t)x0 * kCovGridW / ctx->sw);
  int c1 = (int)std::ceil((double)x1 * kCovGridW / ctx->sw);
  int r0 = (int)((int64_t)y0 * kCovGridH / ctx->sh);
  int r1 = (int)std::ceil((double)y1 * kCovGridH / ctx->sh);
  auto& cells = *ctx->cells;
  for (int r = r0; r < r1 && r < kCovGridH; ++r)
    for (int c = c0; c < c1 && c < kCovGridW; ++c)
      cells[(size_t)r * kCovGridW + c] = 1;
  ctx->counted++;
  return TRUE;
}

double coveragePoll() {
  double now = platformGetTime();
  if (now - g_covLastPoll >= kCovPollSec) {
    g_covLastPoll = now;
    int sw = GetSystemMetrics(SM_CXSCREEN);
    int sh = GetSystemMetrics(SM_CYSCREEN);
    if (sw > 0 && sh > 0) {
      static std::vector<uint8_t> cells;
      cells.assign((size_t)kCovGridW * kCovGridH, 0);
      CovCtx ctx{&cells, sw, sh, 0, 0};
      EnumWindows(covEnumProc, (LPARAM)&ctx);
      int covered = 0;
      for (uint8_t v : cells) covered += v;
      g_covRatio = (double)covered / ((double)kCovGridW * kCovGridH);
      if (s_active)
        dbgPrint("[desktop] coverage=%.3f (%d/%d) counted=%d ghostCp=%d\n",
                 g_covRatio, covered, kCovGridW * kCovGridH,
                 ctx.counted, ctx.skippedCp);
    }
  }
  if (g_covOverride >= 0.0)
    return g_covOverride;  // 注入值驱动分档状态机(测试/调试)
  return g_covRatio;
}

/// 当前静态图片是否有 天气/水面/树林/草地/挂饰/布料/粒子 数据 (#2334)
bool staticImageHasFxData() {
  const auto& wp = weather::params();
  if (wp.skyEnabled || wp.oceanEnabled) return true;  // 动态天空/3D海洋
  if (wp.precipKind != 0 || wp.lightning > 0.0f) return true;  // 天气粒子联动
  if (hasWaterSurfaceCurves()) return true;   // 水面（水波mask）
  if (hasForestSwayCurves() || hasGrassSwayCurves()) return true;  // 树林/草地
  if (hasOrnamentCurves()) return true;       // 挂饰
  if (hasSoftbodyCurves(g_overlay.currentCurves())) return true;  // 布料
  if (hasActiveParticleEffect()) return true;  // 粒子
  return false;
}

}  // namespace

double desktopWallpaperGetCoverageOverride() { return g_covOverride; }
void desktopWallpaperSetCoverageOverride(double v) {
  g_covOverride = v < 0.0 ? -1.0 : (v > 1.0 ? 1.0 : v);
}

double desktopWallpaperCoverage() { return coveragePoll(); }  // 检测本身不限驻留(调试可观测)

int desktopWallpaperFpsCap() {
  if (!s_active) return 0;
  double cov = coveragePoll();
  // 升档立即（>50%→20fps, >75%→10fps）；降档带迟滞防抖（≤70/≤45）
  int raw = (cov > 0.75) ? 2 : (cov > 0.50) ? 1 : 0;
  if (raw > g_covTier) {
    g_covTier = raw;
    dbgPrint("[desktop] coverage tier up -> %d (cov=%.3f)\n", g_covTier, cov);
  } else if (g_covTier == 2 && cov <= 0.70) {
    g_covTier = (cov > 0.50) ? 1 : 0;
    dbgPrint("[desktop] coverage tier down -> %d (cov=%.3f)\n", g_covTier, cov);
  } else if (g_covTier == 1 && cov <= 0.45) {
    g_covTier = 0;
    dbgPrint("[desktop] coverage tier down -> 0 (cov=%.3f)\n", cov);
  }
  return g_covTier == 2 ? 10 : (g_covTier == 1 ? 20 : 0);
}

bool desktopWallpaperFullyCovered() {
  if (!s_active) return false;
  double cov = coveragePoll();
  if (!g_covFull && cov >= 0.995) {
    g_covFull = 1;  // 全遮蔽 → 跳过渲染（无可见输出）
    dbgPrint("[desktop] fully covered -> skip render (cov=%.3f)\n", cov);
  } else if (g_covFull && cov <= 0.985) {
    g_covFull = 0;
    dbgPrint("[desktop] coverage restored -> resume render (cov=%.3f)\n", cov);
  }
  return g_covFull != 0;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
bool desktopWallpaperEnable(DesktopWallpaperFitMode mode) {
  auto& v = g_viewer;
  std::string mediaPath = v.images.source(v.images.currentIndex());
  if (mediaPath.empty()) mediaPath = v.currentSource;

  // 内嵌图片 (embedded://fcc.jpg)：写为持久文件，用真实路径替换
  if (mediaPath.find("embedded://") == 0) {
    std::string realPath = ensureEmbeddedWallpaperFile();
    if (realPath.empty()) {
      v.showToast(_("无法设为桌面背景"));
      return false;
    }
    mediaPath = realPath;
  }

  if (mediaPath.empty()) {
    v.showToast(_("无法设为桌面背景"));
    return false;
  }

  s_currentMode = mode;

  std::wstring wallPath;
  bool haveStill = exportCurrentToWallpaperFile(wallPath, mode);
  bool isLiveMedia = v.isVideo || v.isAnimatedGif || v.isMusic;

  // 视频/音乐：静态壁纸导出失败仍可进入直播桌面模式（WorkerW 继续播放）
  if (!haveStill && !isLiveMedia) {
    v.showToast(_("设为桌面背景失败"));
    return false;
  }

  // #2334 静态图无 天气/水面/树林/草地/挂饰/布料/粒子 数据，或特效级别=无 —
  // 用系统壁纸模式设置（live 画面与静图无异，fcc 驻留纯烧算力）；
  // 视频/GIF/音乐为动态内容仍走 fcc。本进程不进桌面模式，仅设壁纸+记账。
  const bool fxLevelOff = aq::effectsDisabled() || aq::fastRenderBypass();
  if (!isLiveMedia && (!staticImageHasFxData() || fxLevelOff)) {
    savePreviousWallpaper();
    if (!applySystemWallpaper(wallPath, mode)) {
      v.showToast(_("设为桌面背景失败"));
      return false;
    }
    killOtherDesktopInstances();  // 终止旧桌面驻留进程
    g_config.desktopWallpaperLive = false;
    persistConfig(true, mediaPath, (int)mode);  // 含 settingsSaveNow
    setAutorun(false);  // 无驻留进程则无需登录自启（恢复按 live=false 跳过）
    v.showToast(_("已设为 桌面背景"));
    dbgPrint("[desktop] system wallpaper mode (noData=%d fxOff=%d) path=%s\n",
             (int)!staticImageHasFxData(), (int)fxLevelOff, mediaPath.c_str());
    return true;
  }

  // 在替换系统壁纸之前保存原壁纸（已有有效备份则不会覆盖）
  savePreviousWallpaper();

  if (haveStill) {
    if (!applySystemWallpaper(wallPath, mode)) {
      if (!isLiveMedia) {
        v.showToast(_("设为桌面背景失败"));
        return false;
      }
      dbgPrint("[desktop] SPI wallpaper failed, continuing live mode\n");
    }
  }

  killOtherDesktopInstances();
  s_active = true;
  markDesktopProp(true);
  writeDesktopPid();

  // 音量策略：Clone 维持当前音量, Fit/Stretch 静音
  if (mode == DesktopWallpaperFitMode::Clone) {
    g_config.desktopWallpaperVolume = v.videoVolume;
  } else {
    g_config.desktopWallpaperVolume = 0;
    if (isLiveMedia) media::setVolume(0);
  }

  g_config.desktopWallpaperLive = true;  // live 驻留模式（有数据且特效非无）#2334
  persistConfig(true, mediaPath, (int)mode);
  setAutorun(true);
  desktopWallpaperApplyWindow();

  v.showToast(_("已设为 桌面背景"));
  dbgPrint("[desktop] enabled path=%s wallpaper=%s still=%d\n", mediaPath.c_str(),
           haveStill ? wideToUtf8(wallPath).c_str() : "(none)", (int)haveStill);
  return true;
}

bool desktopWallpaperDisable() {
  auto& v = g_viewer;

  // 若桌面模式在其他进程，先终止它
  DWORD myPid = GetCurrentProcessId();
  DWORD other = readDesktopPid();
  if (other && other != myPid) {
    HANDLE hProc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, other);
    if (hProc) {
      TerminateProcess(hProc, 0);
      WaitForSingleObject(hProc, 2000);
      CloseHandle(hProc);
      dbgPrint("[desktop] killed desktop PID=%lu on cancel\n", other);
    }
  }

  s_active = false;
  s_currentMode = DesktopWallpaperFitMode::Fit;
  detachDesktopWindow();
  clearDesktopPid();
  // 先恢复系统壁纸并刷新桌面，再删 fcc 缓存（避免灰屏）
  restorePreviousWallpaper();
  setAutorun(false);
  persistConfig(false, {});
  std::error_code ec;
  fs::remove(fs::path(utf8ToWide(wallpaperCachePath())), ec);
  // 清理内嵌图片持久化文件
  fs::remove(fs::path(utf8ToWide(wallpaperCacheDir() + "\\desktop_wallpaper_embedded.jpg")), ec);
  refreshDesktopAfterWallpaperChange();

  v.showToast(_("已取消 桌面背景"));
  dbgPrint("[desktop] disabled\n");
  return true;
}

/// 卸载器专用：无窗口恢复系统壁纸 + 清理自启/PID/配置。
/// 与 desktopWallpaperDisable 的差异：不弹 Toast、不操作窗口（headless CLI 环境无 UI）。
bool desktopWallpaperDisableForUninstall() {
  if (!s_active) {
    // 若桌面模式进程还活着（非本进程），先终止，避免残留 WorkerW 子窗口
    DWORD myPid = GetCurrentProcessId();
    DWORD other = readDesktopPid();
    if (other && other != myPid) {
      HANDLE hProc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, other);
      if (hProc) {
        TerminateProcess(hProc, 0);
        WaitForSingleObject(hProc, 2000);
        CloseHandle(hProc);
        dbgPrint("[desktop] killed desktop PID=%lu for uninstall\n", other);
      }
    }
  }
  s_active = false;
  s_currentMode = DesktopWallpaperFitMode::Fit;
  clearDesktopPid();
  // 先恢复系统壁纸再清缓存（避免灰屏），随后清开机自启 + 复位配置（fcc.json 将随用户数据保留）
  restorePreviousWallpaper();
  setAutorun(false);
  persistConfig(false, {});
  // 清理 fcc 生成的壁纸缓存文件（原用户壁纸备份已在 restore 中归还/清理）
  std::error_code ec;
  fs::remove(fs::path(utf8ToWide(wallpaperCachePath())), ec);
  fs::remove(fs::path(utf8ToWide(wallpaperCacheDir() + "\\desktop_wallpaper_embedded.jpg")), ec);
  refreshDesktopAfterWallpaperChange();
  dbgPrint("[desktop] disabled for uninstall\n");
  return true;
}

/// 是否可取消（本进程桌面模式，或配置/PID 表明桌面背景已启用）
bool desktopWallpaperCanCancel() {
  if (s_active || g_config.desktopWallpaperEnabled)
    return true;
  DWORD pid = readDesktopPid();
  return pid != 0 && desktopWallpaperIsProtectedPid(pid);
}


bool desktopWallpaperPrepareStartup(bool cliFlag, std::string& pathArg) {
  // 仅 --desktop-wallpaper（登录自启）进入恢复；普通启动不抢路径
  if (!cliFlag) return false;
  if (!g_config.desktopWallpaperEnabled && g_config.desktopWallpaperPath.empty()) {
    dbgPrint("[desktop] --desktop-wallpaper but nothing saved\n");
    return false;
  }
  if (!g_config.desktopWallpaperLive) {
    // #2334 系统壁纸模式（无数据静图）：壁纸已由系统显示，无需 fcc 驻留恢复
    dbgPrint("[desktop] system wallpaper mode, skip live restore\n");
    return false;
  }

  if (pathArg.empty() || pathArg.find("embedded://") == 0) {
    if (g_config.desktopWallpaperPath.empty()) {
      dbgPrint("[desktop] restore requested but no saved path\n");
      return false;
    }
    pathArg = g_config.desktopWallpaperPath;
    g_viewer.embeddedDisplay = false;
  }

  s_active = true;
  switch (g_config.desktopWallpaperMode) {
    case 1:  s_currentMode = DesktopWallpaperFitMode::Stretch; break;
    case 2:  s_currentMode = DesktopWallpaperFitMode::Clone;   break;
    default: s_currentMode = DesktopWallpaperFitMode::Fit;     break;
  }
  writeDesktopPid();

  // 恢复桌面模式保存的音量（Clone=原音量, Fit/Stretch=0静音）
  if (g_config.desktopWallpaperVolume >= 0)
    g_viewer.videoVolume = g_config.desktopWallpaperVolume;

  dbgPrint("[desktop] startup restore path=%s\n", pathArg.c_str());
  return true;
}

#endif // _WIN32
