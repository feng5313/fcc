// ============================================================================
// fcc i18n — 多语言支持
// 参考 GNU gettext / Qt tr() / Unity I2Loc 的设计
// 语言选择持久化到 fcc.json "language"; 自定义语言/译文仅经 lua/插件/
// RPC 运行期注册(#2624风主令: language.json 已废除, 不再落盘/读取)
// 默认English, 支持中文, 日本語, Français, Deutsch, Español + 自定义扩展
// ============================================================================
#pragma once
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstdint>
#include <mutex>   // setTranslation(lua worker运行期注册) vs tr(渲染线程)并发保护

// Supported languages
enum class Language {
    en_US = 0,   // English (默认)
    zh_CN = 1,   // 中文
    ja_JP = 2,   // 日本語
    fr_FR = 3,   // Français
    de_DE = 4,   // Deutsch
    es_ES = 5,   // Español
    custom = 99, // 用户自定义
};

// Translation entry: key → translated text
struct LanguageData {
    std::string code;      // e.g. "zh_CN", "en_US"
    std::string name;      // e.g. "中文", "English" (空→UI显示code)
    std::unordered_map<std::string, std::string> translations;
    bool loaded = false;   // #2233 懒加载: json是否已读入(启动只注册条目)
    bool official = false; // 内置官方语言(res/i18n/<code>.json); 非官方不读文件
    // 运行期注册(lua/插件)的key: 懒加载merge不得覆盖(运行期>官方json)。
    std::unordered_set<std::string> runtimeKeys;
};

class I18n {
public:
    static I18n& instance();

    // Initialize with default language (zh_CN)
    void init();

    // Set current language by code
    void setLanguage(const std::string& code);
    void setLanguage(Language lang);
    std::string currentLanguageCode() const { return m_currentCode; }
    std::string currentLanguageName() const;

    // Get list of available languages (加锁返回副本: 运行期注册线程可并发)
    std::vector<std::pair<std::string, std::string>> availableLanguages() const;

    // Main translate function: returns translated string
    // If key not found in current language, falls back to key itself (which is Chinese)
    const char* tr(const char* key) const;
    // Wide version returning std::string
    std::string trs(const std::string& key) const;

    // Add a custom language (运行期可调; list去重; 线程安全)
    void addLanguage(const std::string& code, const std::string& name);
    // Set translation for a key in a specific language
    // (新code自动登记进可选列表, name空→UI显示code; 运行期注册优先于官方json懒加载)
    void setTranslation(const std::string& langCode, const std::string& key, const std::string& value);
    // 从任意路径读取语言配置json并合并(值=运行期注册, 覆盖既有; 懒加载不得覆盖)。
    // json格式兼容: {"name"?:..,"translations":{...}}单语种 / {"languages":{code:{...}}}
    // / dumpAll输出{code:{name,translations}}。langCode指定归属(单语种json必需)。
    bool loadLanguageFile(const std::string& path, const std::string& langCode);

    // 指定语言查询(不切换当前语言, 无副作用; 未注册回退key原文)
    std::string trIn(const std::string& langCode, const char* key) const;

    // Check if a key exists in current language
    bool hasTranslation(const std::string& key) const;

    // Dump full runtime translation table to JSON file
    // (--i18n-dump CLI: official res/i18n + 运行期注册合并结果)
    bool dumpAll(const std::string& path) const;

private:
    I18n();
    void initDefaults();
    // #2233 懒加载: 首次查询某语言时读入其json(调用者须已持m_rwMtx)
    void ensureLangLoadedLocked(const std::string &code) const;
    mutable std::string m_i18nDir;   // initDefaults定位的数据目录

    // 运行期翻译注册(lua worker)与查询(渲染线程)并发保护。
    // unordered_map节点稳定(插入不失效既有元素引用) — tr()解锁后返回
    // 元素内部c_str()仍安全(无erase路径)。
    mutable std::mutex m_rwMtx;

    // alignas(64) 防止false sharing和内存对齐导致的SSO损坏
    alignas(64) std::string m_currentCode = "en_US";

    // All languages: code → LanguageData (mutable: 懒加载按需填充)
    mutable std::unordered_map<std::string, LanguageData> m_languages;

    // refine3 项17: 当前语言扁平 key 缓存(单次哈希查找替代双层 find)。
    // COW: 切换语言/注册译文时重建; tr() 只读。调用者持 m_rwMtx。
    mutable std::unordered_map<std::string, std::string> m_flatCache;
    void rebuildFlatCacheLocked() const;

    // Available languages list (code, name)
    std::vector<std::pair<std::string, std::string>> m_availableList;
};

// Convenience macro for translation
#define _(key) I18n::instance().tr(key)
#define _s(key) I18n::instance().trs(key)
