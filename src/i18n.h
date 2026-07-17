// ============================================================================
// fcc i18n — 多语言支持
// 参考 GNU gettext / Qt tr() / Unity I2Loc 的设计
// 多语言数据持久化到 language.json
// 默认English, 支持简体中文, 日本語, Français, Deutsch, Español, 繁體中文 + 自定义扩展
// ============================================================================
#pragma once
#include <string>
#include <unordered_map>
#include <vector>
#include <cstdint>

// Supported languages
enum class Language {
    en_US = 0,   // English (默认)
    zh_CN = 1,   // 简体中文
    ja_JP = 2,   // 日本語
    fr_FR = 3,   // Français
    de_DE = 4,   // Deutsch
    es_ES = 5,   // Español
    zh_HK = 6,   // 繁體中文
    custom = 99, // 用户自定义
};

// Translation entry: key → translated text
struct LanguageData {
    std::string code;      // e.g. "zh_CN", "en_US"
    std::string name;      // e.g. "简体中文", "English"
    std::unordered_map<std::string, std::string> translations;
};

class I18n {
public:
    static I18n& instance();

    // Initialize with default language (zh_CN)
    void init();

    // Load/save language.json
    void load(const std::string& path);
    void save(const std::string& path) const;

    // Set current language by code
    void setLanguage(const std::string& code);
    void setLanguage(Language lang);
    std::string currentLanguageCode() const { return m_currentCode; }
    std::string currentLanguageName() const;

    // Get list of available languages
    const std::vector<std::pair<std::string, std::string>>& availableLanguages() const;

    // Main translate function: returns translated string
    // If key not found in current language, falls back to key itself (which is Chinese)
    const char* tr(const char* key) const;
    // Wide version returning std::string
    std::string trs(const std::string& key) const;

    // Add a custom language
    void addLanguage(const std::string& code, const std::string& name);
    // Set translation for a key in a specific language
    void setTranslation(const std::string& langCode, const std::string& key, const std::string& value);

    // Check if a key exists in current language
    bool hasTranslation(const std::string& key) const;

private:
    I18n();
    void initDefaults();

    // alignas(64) 防止false sharing和内存对齐导致的SSO损坏
    alignas(64) std::string m_currentCode = "en_US";
    std::string m_jsonPath;

    // All languages: code → LanguageData
    std::unordered_map<std::string, LanguageData> m_languages;

    // Available languages list (code, name)
    std::vector<std::pair<std::string, std::string>> m_availableList;
};

// Convenience macro for translation
#define _(key) I18n::instance().tr(key)
#define _s(key) I18n::instance().trs(key)
