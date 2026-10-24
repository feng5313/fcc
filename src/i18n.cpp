// ============================================================================
// fcc i18n — Multi-language implementation
// ============================================================================
#include "i18n.h"
#include "log.h"
#include "fpk.h"

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using json = nlohmann::json;

I18n &I18n::instance() {
  static I18n inst;
  return inst;
}

I18n::I18n() { initDefaults(); }

// ---------------------------------------------------------------------------
// i18n 数据外置 res/i18n/*.json:
// 官方 6 语言翻译在 res/i18n/<code>.json(重复 key 后值覆盖, 与
// unordered_map operator[] 语义一致), 单例构造时一次性加载。
//  - 目录定位: <ancestor>/res/i18n (dev, ≤4级, 同 shader_manager)
//    → <exe>/i18n (安装布局) → res/i18n (cwd)
//  - 加载失败: 该语言表为空, tr() 回退中文 key(UI 仍可用) + dbgPrint 警告
//    — 与 shaders 部署缺失同级的可诊断降级, 不静默
//  - language.json(用户自定义翻译) 合并覆盖, 见 load()
// ---------------------------------------------------------------------------

static bool i18nDirExists(const std::string &utf8Path) {
#ifdef _WIN32
  int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0);
  if (wlen <= 0)
    return false;
  std::wstring w(wlen, 0);
  MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, w.data(), wlen);
  DWORD attr = GetFileAttributesW(w.c_str());
  if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
    return true;
  return fpk::vfsDirExists(utf8Path);
#else
  std::error_code ec;
  if (std::filesystem::is_directory(std::filesystem::path(utf8Path), ec))
    return true;
  return fpk::vfsDirExists(utf8Path);
#endif
}

static std::string i18nExeDir() {
#ifdef _WIN32
  wchar_t exePathW[MAX_PATH];
  if (GetModuleFileNameW(nullptr, exePathW, MAX_PATH) > 0) {
    std::wstring ws(exePathW);
    size_t pos = ws.find_last_of(L'\\');
    if (pos != std::wstring::npos) {
      std::wstring dir = ws.substr(0, pos);
      int len = WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0,
                                    nullptr, nullptr);
      if (len > 0) {
        std::string out(len - 1, 0);
        WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, out.data(), len,
                            nullptr, nullptr);
        return out;
      }
    }
  }
#endif
  return std::string();
}

// UTF-8 路径 → wide stream 打开(非 ASCII 安装目录支持; load/save/dump 共用)
static std::ifstream i18nOpenIn(const std::string &utf8Path) {
  std::ifstream ifs;
#ifdef _WIN32
  int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0);
  if (wlen > 0) {
    std::wstring w(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, w.data(), wlen);
    ifs.open(w);
  }
#else
  ifs.open(utf8Path);
#endif
  return ifs;
}

static std::ofstream i18nOpenOut(const std::string &utf8Path) {
  std::ofstream ofs;
#ifdef _WIN32
  int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0);
  if (wlen > 0) {
    std::wstring w(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, w.data(), wlen);
    ofs.open(w);
  }
#else
  ofs.open(utf8Path);
#endif
  return ofs;
}

// 官方语言表(顺序=设置面板显示顺序, English first — 与旧内置一致)
static const struct {
  const char *code;
  const char *name;
} kOfficialLangs[] = {
    {"en_US", "English"}, {"zh_CN", "中文"},  {"ja_JP", "日本語"},
    {"fr_FR", "Français"}, {"de_DE", "Deutsch"}, {"es_ES", "Español"},
};

void I18n::initDefaults() {
  // 1. 定位 i18n 数据目录
  std::string i18nDir;
  {
    std::string exe = i18nExeDir();
    if (!exe.empty()) {
      std::string dir = exe;
      for (auto &c : dir)
        if (c == '\\')
          c = '/';
      for (int up = 0; up < 4 && !dir.empty(); up++) {
        size_t p = dir.find_last_of('/');
        if (p == std::string::npos)
          break;
        dir = dir.substr(0, p);
        if (dir.empty())
          break;
        std::string cand = dir + "/res/i18n";
        if (i18nDirExists(cand)) {
          i18nDir = cand;
          break;
        }
      }
      if (i18nDir.empty()) {
        std::string c1 = exe + "\\i18n";
        if (i18nDirExists(c1))
          i18nDir = c1;
      }
      if (i18nDir.empty()) {
        std::string cRes = exe + "/res/i18n";
        for (auto &c : cRes)
          if (c == '\\')
            c = '/';
        if (i18nDirExists(cRes) || fpk::vfsDirExists(cRes) ||
            fpk::dirExists("res/i18n"))
          i18nDir = cRes;
      }
    }
    if (i18nDir.empty() && i18nDirExists("res/i18n"))
      i18nDir = "res/i18n";
  }
  if (i18nDir.empty())
    dbgPrint("[i18n] WARNING: 未找到 i18n 数据目录(res/i18n 或 exe/i18n), "
             "全部语言回退中文key — 部署不完整?\n");
  m_i18nDir = i18nDir;

  // 2. 官方语言注册 (#2233 启动提速: 只注册条目不读json — 8语言json
  //    读取+解析~28ms挪出启动关键路径, 首次查询时懒加载当前语言)
  m_availableList.clear();
  for (const auto &olf : kOfficialLangs) {
    m_availableList.push_back({olf.code, olf.name});
    LanguageData &ld = m_languages[olf.code];
    ld.code = olf.code;
    ld.name = olf.name;
    ld.official = true; // 仅此标志的语言才从res/i18n懒加载
  }
}

// 登记语种进可选列表(调用者持m_rwMtx); 已存在则刷新显示名。
static void registerAvailableLocked(
    std::unordered_map<std::string, LanguageData> &langs,
    std::vector<std::pair<std::string, std::string>> &list,
    const std::string &code, const std::string &name) {
  LanguageData &ld = langs[code];
  if (ld.code.empty())
    ld.code = code;
  if (!name.empty())
    ld.name = name;
  for (auto &p : list) {
    if (p.first == code) {
      p.second = ld.name;
      return;
    }
  }
  list.push_back({code, ld.name});
}

// #2233 懒加载: 读入指定语言json(调用者须已持m_rwMtx)。
// 失败时loaded也置true(避免每次查询重试IO), 该语言回退中文key。
// 仅official语言读本目录; 运行期注册键(runtimeKeys)不被文件覆盖(运行期赢)。
void I18n::ensureLangLoadedLocked(const std::string &code) const {
  auto it = m_languages.find(code);
  if (it == m_languages.end() || it->second.loaded) return;
  LanguageData &ld = it->second;
  ld.loaded = true;
  if (m_i18nDir.empty() || !ld.official) return;
  std::string path = m_i18nDir + "/" + code + ".json";
  try {
    json j;
    bool got = false;
    {
      std::ifstream ifs = i18nOpenIn(path);
      if (ifs.is_open()) {
        ifs >> j;
        ifs.close();
        got = true;
      }
    }
    if (!got) {
      std::vector<uint8_t> bytes;
      if (fpk::vfsRead(path, bytes) && !bytes.empty()) {
        j = json::parse(bytes.begin(), bytes.end());
        got = true;
      }
    }
    if (!got) {
      dbgPrint("[i18n] 打开失败: %s\n", path.c_str());
      return;
    }
    if (j.contains("name") && j["name"].is_string())
      ld.name = j["name"].get<std::string>();
    if (j.contains("translations") && j["translations"].is_object()) {
      ld.translations.reserve(j["translations"].size());
      for (auto &[key, val] : j["translations"].items()) {
        if (ld.runtimeKeys.count(key))
          continue; // 运行期注册(lua/插件/loadLanguageFile)优先于官方文件
        ld.translations[key] = val.get<std::string>();
      }
    }
  } catch (const std::exception &e) {
    dbgPrint("[i18n] 加载 %s 失败: %s\n", path.c_str(), e.what());
  }
}

void I18n::init() {
  m_currentCode = "en_US"; // fallback default

#ifdef _WIN32
  LANGID uiLang = GetUserDefaultUILanguage();
  DWORD primary = PRIMARYLANGID(uiLang);
  DWORD sub = SUBLANGID(uiLang);
  switch (primary) {
  case LANG_CHINESE:
    m_currentCode = "zh_CN";
    break;
  case LANG_JAPANESE:
    m_currentCode = "ja_JP";
    break;
  case LANG_FRENCH:
    m_currentCode = "fr_FR";
    break;
  case LANG_GERMAN:
    m_currentCode = "de_DE";
    break;
  case LANG_SPANISH:
    m_currentCode = "es_ES";
    break;
  default:
    m_currentCode = "en_US";
    break;
  }
  // Use Wide API for exe path to support non-ASCII directories
  wchar_t exePathW[MAX_PATH];
  if (GetModuleFileNameW(nullptr, exePathW, MAX_PATH) > 0) {
    std::wstring ws(exePathW);
    size_t pos = ws.find_last_of(L'\\');
    if (pos != std::wstring::npos) {
      std::wstring dir = ws.substr(0, pos);
      std::wstring jsonPathW = dir + L"\\language.json";
      // Convert to UTF-8 for internal use
      int len = WideCharToMultiByte(CP_UTF8, 0, jsonPathW.c_str(), -1, nullptr, 0, nullptr, nullptr);
      if (len > 0) {
        std::string jsonPath(len - 1, 0);
        WideCharToMultiByte(CP_UTF8, 0, jsonPathW.c_str(), -1, jsonPath.data(), len, nullptr, nullptr);
        m_jsonPath = jsonPath;
        // Use wide path for filesystem::exists to avoid ACP issues
        DWORD attr = GetFileAttributesW(jsonPathW.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES) {
          // language.json 仅在已存在时加载(用户自定义翻译覆盖官方
          // res/i18n/*.json); 不 dump 全量副本(官方数据随安装包分发,
          // 无需在用户盘上再复制一份)
          load(jsonPath);
        }
      }
    }
  }
#endif
}

void I18n::load(const std::string &path) {
  std::lock_guard<std::mutex> lk(m_rwMtx);
  m_jsonPath = path;
  // MSVC: fs::path(const std::string&) interprets as ACP, not UTF-8.
  // Use wide path for filesystem operations.
  std::wstring wpath;
#ifdef _WIN32
  {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen > 0) {
      wpath.resize(wlen - 1);
      MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    }
  }
  if (!wpath.empty() &&
      GetFileAttributesW(wpath.c_str()) == INVALID_FILE_ATTRIBUTES) {
    // 缺失时不自动 save 全量(官方翻译更新才不会被用户盘旧快照覆盖);
    // 静默空表即可
    return;
  }
#else
  if (!std::filesystem::exists(path)) {
    return;
  }
#endif
  try {
    std::ifstream ifs = i18nOpenIn(path);
    json j;
    ifs >> j;
    ifs.close();

    // NOTE: current_language is intentionally NOT read from language.json.
    // Language selection is stored ONLY in fcc.json (by settingsInit).
    // language.json stores custom translations only.

    // Load custom languages (merge over defaults)
    if (j.contains("languages") && j["languages"].is_object()) {
      for (auto &[code, langData] : j["languages"].items()) {
        if (code == "zh_CN")
          continue; // zh_CN is always identity

        LanguageData &ld = m_languages[code];
        ld.code = code;
        if (langData.contains("name"))
          ld.name = langData["name"].get<std::string>();
        if (langData.contains("translations") &&
            langData["translations"].is_object()) {
          for (auto &[key, val] : langData["translations"].items()) {
            ld.translations[key] = val.get<std::string>();
            // 用户自定义覆盖项: 登记后官方json懒加载不得覆盖(恢复#2233前语义)
            ld.runtimeKeys.insert(key);
          }
        }

        // Add to available list if not present
        bool found = false;
        for (auto &p : m_availableList) {
          if (p.first == code) {
            found = true;
            break;
          }
        }
        if (!found) {
          m_availableList.push_back({code, ld.name});
        }
      }
    }
  } catch (const std::exception &e) {
    dbgPrint("[i18n] Failed to load language.json: %s\n", e.what());
  }
}

void I18n::save(const std::string &path) const {
  std::lock_guard<std::mutex> lk(m_rwMtx); // 与运行期注册并发保护(遍历m_languages)
  try {
    json j;
    // NOTE: current_language is intentionally NOT written to language.json.
    // Language selection is stored ONLY in fcc.json.
    // language.json stores custom translations only.
    j["languages"] = json::object();

    for (auto &[code, ld] : m_languages) {
      if (code == "zh_CN")
        continue; // Don't save identity language

      json langObj;
      langObj["name"] = ld.name;
      langObj["translations"] = json::object();
      for (auto &[key, val] : ld.translations) {
        langObj["translations"][key] = val;
      }
      j["languages"][code] = langObj;
    }

    std::ofstream ofs = i18nOpenOut(path);
    ofs << j.dump(2);
    ofs.close();
  } catch (const std::exception &e) {
    dbgPrint("[i18n] Failed to save language.json: %s\n", e.what());
  }
}

// --i18n-dump — 导出运行期完整翻译表(官方 res/i18n/*.json +
// language.json 用户自定义合并后的最终结果), 供翻译编辑
// 工具使用。格式: { "<code>": {"name":..., "translations":{...}}, ... }
bool I18n::dumpAll(const std::string &path) const {
  try {
    json j = json::object();
    // #2233 懒加载: dump需完整表 — 全部语言读入(运行期注册语种无文件, 仅官方)
    // 全程持锁: 运行期注册(lua worker)可并发修改m_languages
    std::lock_guard<std::mutex> lk(m_rwMtx);
    for (const auto &olf : kOfficialLangs)
      ensureLangLoadedLocked(olf.code);
    // 官方语言按固定顺序, 自定义语言随后
    for (const auto &olf : kOfficialLangs) {
      auto it = m_languages.find(olf.code);
      if (it == m_languages.end())
        continue;
      json langObj;
      langObj["name"] = it->second.name;
      langObj["translations"] = json::object();
      for (auto &[key, val] : it->second.translations)
        langObj["translations"][key] = val;
      j[olf.code] = langObj;
    }
    for (auto &[code, ld] : m_languages) {
      if (j.contains(code))
        continue;
      json langObj;
      langObj["name"] = ld.name;
      langObj["translations"] = json::object();
      for (auto &[key, val] : ld.translations)
        langObj["translations"][key] = val;
      j[code] = langObj;
    }
    std::ofstream ofs = i18nOpenOut(path);
    if (!ofs.is_open())
      return false;
    ofs << j.dump(1, ' ', false) << '\n'; // ensure_ascii=false: UTF-8 原文
    ofs.close();
    return ofs.good();
  } catch (const std::exception &e) {
    dbgPrint("[i18n] Failed to dump i18n table: %s\n", e.what());
    return false;
  }
}

void I18n::setLanguage(const std::string &code) {
  std::lock_guard<std::mutex> lk(m_rwMtx);
  if (m_languages.count(code)) {
    m_currentCode = code;
  }
}

void I18n::setLanguage(Language lang) {
  std::lock_guard<std::mutex> lk(m_rwMtx);
  switch (lang) {
  case Language::en_US:
    m_currentCode = "en_US";
    break;
  case Language::zh_CN:
    m_currentCode = "zh_CN";
    break;
  case Language::ja_JP:
    m_currentCode = "ja_JP";
    break;
  case Language::fr_FR:
    m_currentCode = "fr_FR";
    break;
  case Language::de_DE:
    m_currentCode = "de_DE";
    break;
  case Language::es_ES:
    m_currentCode = "es_ES";
    break;
  default:
    m_currentCode = "en_US";
    break;
  }
}

std::string I18n::currentLanguageName() const {
  std::lock_guard<std::mutex> lk(m_rwMtx); // 运行期注册线程可并发push_back
  for (auto &p : m_availableList) {
    if (p.first == m_currentCode)
      return p.second;
  }
  return m_currentCode;
}

std::vector<std::pair<std::string, std::string>>
I18n::availableLanguages() const {
  std::lock_guard<std::mutex> lk(m_rwMtx);
  return m_availableList; // 副本(运行期注册线程可并发push_back)
}

const char *I18n::tr(const char *key) const {
  if (!key)
    return "";

  // 并发保护(lua worker setTranslation与渲染线程tr同时发生)
  // (unordered_map元素引用稳定: 解锁后返回元素内部指针仍安全, 无erase路径)
  std::lock_guard<std::mutex> lk(m_rwMtx);
  // #2233 懒加载: 首次查询时读入当前语言json
  ensureLangLoadedLocked(m_currentCode);
  // Current language lookup
  auto it = m_languages.find(m_currentCode);
  if (it != m_languages.end()) {
    auto tit = it->second.translations.find(key);
    if (tit != it->second.translations.end())
      return tit->second.c_str();
  }

  // Fallback: key itself is Chinese text, serves as final fallback
  return key;
}

std::string I18n::trs(const std::string &key) const {
  return std::string(tr(key.c_str()));
}

void I18n::addLanguage(const std::string &code, const std::string &name) {
  std::lock_guard<std::mutex> lk(m_rwMtx);
  registerAvailableLocked(m_languages, m_availableList, code, name);
}

void I18n::setTranslation(const std::string &langCode, const std::string &key,
                          const std::string &value) {
  std::lock_guard<std::mutex> lk(m_rwMtx);
  LanguageData &ld = m_languages[langCode];
  if (ld.code.empty())
    ld.code = langCode;
  ld.translations[key] = value;
  ld.runtimeKeys.insert(key);
  // 新语种自动登记进可选列表(name空→UI显示code)
  bool known = false;
  for (auto &p : m_availableList)
    if (p.first == langCode) {
      known = true;
      break;
    }
  if (!known)
    registerAvailableLocked(m_languages, m_availableList, langCode, ld.name);
}

// 任意路径语言配置json → 合并入内存表(值=运行期注册级: 覆盖既有, 懒加载不得覆盖)。
bool I18n::loadLanguageFile(const std::string &path,
                            const std::string &langCode) {
  json j;
  try {
    std::ifstream ifs = i18nOpenIn(path);
    if (!ifs.is_open()) {
      dbgPrint("[i18n] loadLanguageFile 打不开: %s\n", path.c_str());
      return false;
    }
    ifs >> j;
  } catch (const std::exception &e) {
    dbgPrint("[i18n] loadLanguageFile 解析失败 %s: %s\n", path.c_str(),
             e.what());
    return false;
  }
  std::lock_guard<std::mutex> lk(m_rwMtx);
  int merged = 0;
  auto mergeEntry = [&](const std::string &code, const json &e) {
    if (!e.is_object())
      return;
    const json *tr = e.contains("translations") && e["translations"].is_object()
                         ? &e["translations"] : nullptr;
    LanguageData &ld = m_languages[code];
    if (ld.code.empty())
      ld.code = code;
    if (e.contains("name") && e["name"].is_string() &&
        !e["name"].get<std::string>().empty())
      ld.name = e["name"].get<std::string>();
    if (tr) {
      for (auto &[key, val] : tr->items()) {
        ld.translations[key] = val.get<std::string>();
        ld.runtimeKeys.insert(key);
        merged++;
      }
    }
    if (tr || !ld.name.empty())
      registerAvailableLocked(m_languages, m_availableList, code, ld.name);
  };
  if (j.contains("languages") && j["languages"].is_object()) {
    for (auto &[code, e] : j["languages"].items())
      if (langCode.empty() || code == langCode)
        mergeEntry(code, e);
    return merged > 0;
  }
  if (j.contains("translations")) { // 单语种形态
    std::string code = langCode;
    if (code.empty() && j.contains("code") && j["code"].is_string())
      code = j["code"].get<std::string>();
    if (code.empty()) {
      dbgPrint("[i18n] loadLanguageFile 单语种json需指定langCode: %s\n",
               path.c_str());
      return false;
    }
    mergeEntry(code, j);
    return merged > 0;
  }
  for (auto &[code, e] : j.items()) // dumpAll形态 {code:{name,translations}}
    if (e.is_object() && e.contains("translations"))
      if (langCode.empty() || code == langCode)
        mergeEntry(code, e);
  return merged > 0;
}

std::string I18n::trIn(const std::string &langCode, const char *key) const {
  if (!key)
    return "";
  std::lock_guard<std::mutex> lk(m_rwMtx);
  ensureLangLoadedLocked(langCode);   // #2233 懒加载
  auto it = m_languages.find(langCode);
  if (it != m_languages.end()) {
    auto tit = it->second.translations.find(key);
    if (tit != it->second.translations.end())
      return tit->second;
  }
  return key;
}

bool I18n::hasTranslation(const std::string &key) const {
  std::lock_guard<std::mutex> lk(m_rwMtx);
  ensureLangLoadedLocked(m_currentCode);   // #2233 懒加载
  auto it = m_languages.find(m_currentCode);
  if (it == m_languages.end())
    return false;
  return it->second.translations.count(key) > 0;
}
