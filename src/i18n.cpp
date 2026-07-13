// ============================================================================
// icc i18n — Multi-language implementation
// ============================================================================
#include "i18n.h"
#include "log.h"

#include <nlohmann/json.hpp>
#include <fstream>
#include <filesystem>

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

I18n& I18n::instance() {
    static I18n inst;
    return inst;
}

I18n::I18n() {
    initDefaults();
}

void I18n::initDefaults() {
    // Built-in default translations for 5 languages
    // Keys are the Chinese text (serves as both key and zh_CN fallback)

    // ---- 简体中文 (zh_CN) — keys ARE the Chinese text, so identity mapping ----
    {
        LanguageData& ld = m_languages["zh_CN"];
        ld.code = "zh_CN";
        ld.name = "简体中文";
        // zh_CN translations are the keys themselves (identity)
    }

    // ---- English (en_US) ----
    {
        LanguageData& ld = m_languages["en_US"];
        ld.code = "en_US";
        ld.name = "English";
        auto& t = ld.translations;
        // Common UI strings
        t["已保存"] = "Saved";
        t["已复制曲线"] = "Curve copied";
        t["已剪切曲线"] = "Curve cut";
        t["已粘贴曲线"] = "Curve pasted";
        t["重做"] = "Redo";
        t["撤销"] = "Undo";
        t["软体编辑"] = "Soft body edit";
        t["右键拖拽"] = "Right-drag";
        t["微风开"] = "Wind: On";
        t["微风关"] = "Wind: Off";
        t["曲线已删除"] = "Curve deleted";
        t["所有曲线已删除"] = "All curves deleted";
        t["暂停"] = "Pause";
        t["播放"] = "Play";
        t["静音"] = "Muted";
        t["音量"] = "Volume";
        t["倍速"] = "Speed";
        t["无图片可保存"] = "No image to save";
        t["解码失败"] = "Decode failed";
        t["保存失败"] = "Save failed";
        t["已另存为"] = "Saved as";
        t["缩放模式"] = "Zoom mode";
        t["切图模式"] = "Switch mode";
        t["用法"] = "Usage";
        t["未指定路径"] = "No path specified";
        t["未找到图片"] = "No images found";
        t["旋转"] = "Rotation";
        t["全屏"] = "Fullscreen";
        t["退出"] = "Exit";
        t["设置"] = "Settings";
        t["关闭"] = "Close";
        t["确定"] = "OK";
        t["取消"] = "Cancel";
        t["应用"] = "Apply";
        t["重置"] = "Reset";
        t["语言"] = "Language";
        t["显示"] = "Display";
        t["缩放"] = "Zoom";
        t["阴影"] = "Shadow";
        t["交互"] = "Interaction";
        t["窗口"] = "Window";
        t["插件"] = "Plugins";
        t["视频"] = "Video";
        t["柔体"] = "Soft body";
        t["布料"] = "Cloth";
        t["物理"] = "Physics";
        t["阴影开关"] = "Shadow on/off";
        t["垂直同步"] = "V-Sync";
        t["始终置顶"] = "Always on top";
        t["预加载数量"] = "Preload count";
        t["边距比例"] = "Fit margin";
        t["网格细分"] = "Mesh divisions";
        t["最小缩放"] = "Min scale";
        t["缩放速度"] = "Zoom speed";
        t["模糊半径"] = "Blur radius";
        t["不透明度"] = "Opacity";
        t["扩散范围"] = "Spread";
        t["信息栏时长"] = "Info bar duration";
        t["动画时长"] = "Animation duration";
        t["JPEG质量"] = "JPEG quality";
        t["面板高度"] = "Panel height";
        t["重力加速度"] = "Gravity";
        t["物理帧率"] = "Physics FPS";
        t["物理缩放"] = "Physics scale";
        t["柔体质量"] = "Soft body mass";
        t["阻尼比"] = "Damping ratio";
        t["约束迭代"] = "Constraint iterations";
        t["碰撞迭代"] = "Collision iterations";
        t["穹顶高度"] = "Dome height";
        t["微风开关"] = "Wind enabled";
        t["微风方向"] = "Wind direction";
        t["微风间隔"] = "Wind interval";
        t["微风力度"] = "Wind force";
        t["自定义按键"] = "Key bindings";
        t["默认值"] = "Default";
        t["键绑定"] = "Key bindings";
        t["鼠标绑定"] = "Mouse bindings";
        t["操作"] = "Action";
        t["说明"] = "Description";
        t["按键"] = "Key";
        t["鼠标"] = "Mouse";
        t["左键"] = "Left button";
        t["右键"] = "Right button";
        t["中键"] = "Middle button";
        t["滚轮"] = "Wheel";
        t["下一张"] = "Next image";
        t["上一张"] = "Previous image";
        t["放大"] = "Zoom in";
        t["缩小"] = "Zoom out";
        t["适配"] = "Fit to screen";
        t["实际大小"] = "Actual size";
        t["保存图片"] = "Save image";
        t["退出程序"] = "Exit program";
        t["文件"] = "File";
        t["编辑"] = "Edit";
        t["视图"] = "View";
        t["帮助"] = "Help";
        t["关于"] = "About";
        t["[删除]"] = "[Del]";
        t["+ 添加"] = "+ Add";
        t["按键中... (Esc取消)"] = "Press key... (Esc to cancel)";
    }

    // ---- 日本語 (ja_JP) ----
    {
        LanguageData& ld = m_languages["ja_JP"];
        ld.code = "ja_JP";
        ld.name = "日本語";
        auto& t = ld.translations;
        t["已保存"] = "保存しました";
        t["已复制曲线"] = "曲線をコピー";
        t["已剪切曲线"] = "曲線を切り取り";
        t["已粘贴曲线"] = "曲線を貼り付け";
        t["重做"] = "やり直し";
        t["撤销"] = "元に戻す";
        t["软体编辑"] = "ソフト編集";
        t["右键拖拽"] = "右ドラッグ";
        t["微风开"] = "風: オン";
        t["微风关"] = "風: オフ";
        t["曲线已删除"] = "曲線を削除";
        t["所有曲线已删除"] = "全曲線を削除";
        t["暂停"] = "一時停止";
        t["播放"] = "再生";
        t["静音"] = "ミュート";
        t["设置"] = "設定";
        t["关闭"] = "閉じる";
        t["语言"] = "言語";
        t["显示"] = "表示";
        t["缩放"] = "ズーム";
        t["阴影"] = "影";
        t["交互"] = "操作";
        t["窗口"] = "ウィンドウ";
        t["插件"] = "プラグイン";
        t["视频"] = "動画";
        t["柔体"] = "ソフト";
        t["布料"] = "クロス";
        t["物理"] = "物理";
        t["下一张"] = "次の画像";
        t["上一张"] = "前の画像";
        t["放大"] = "拡大";
        t["缩小"] = "縮小";
        t["帮助"] = "ヘルプ";
        t["关于"] = "バージョン情報";
        t["[删除]"] = "[削除]";
        t["+ 添加"] = "+ 追加";
        t["按键中... (Esc取消)"] = "キー入力待ち... (Escで取消)";
    }
    {
        LanguageData& ld = m_languages["ko_KR"];
        ld.code = "ko_KR";
        ld.name = "한국어";
        auto& t = ld.translations;
        t["已保存"] = "저장됨";
        t["重做"] = "다시 실행";
        t["撤销"] = "실행 취소";
        t["设置"] = "설정";
        t["关闭"] = "닫기";
        t["语言"] = "언어";
        t["显示"] = "표시";
        t["缩放"] = "확대/축소";
        t["阴影"] = "그림자";
        t["交互"] = "상호작용";
        t["窗口"] = "창";
        t["插件"] = "플러그인";
        t["下一张"] = "다음 이미지";
        t["上一张"] = "이전 이미지";
        t["放大"] = "확대";
        t["缩小"] = "축소";
        t["帮助"] = "도움말";
        t["[删除]"] = "[삭제]";
        t["+ 添加"] = "+ 추가";
        t["按键中... (Esc取消)"] = "키 입력 대기... (Esc 취소)";
    }

    // ---- Español (es_ES) ----
    {
        LanguageData& ld = m_languages["es_ES"];
        ld.code = "es_ES";
        ld.name = "Español";
        auto& t = ld.translations;
        t["已保存"] = "Guardado";
        t["重做"] = "Rehacer";
        t["撤销"] = "Deshacer";
        t["设置"] = "Configuración";
        t["关闭"] = "Cerrar";
        t["语言"] = "Idioma";
        t["显示"] = "Pantalla";
        t["缩放"] = "Zoom";
        t["阴影"] = "Sombra";
        t["交互"] = "Interacción";
        t["窗口"] = "Ventana";
        t["插件"] = "Plugins";
        t["下一张"] = "Imagen siguiente";
        t["上一张"] = "Imagen anterior";
        t["放大"] = "Acercar";
        t["缩小"] = "Alejar";
        t["帮助"] = "Ayuda";
        t["[删除]"] = "[Elim]";
        t["+ 添加"] = "+ Añadir";
        t["按键中... (Esc取消)"] = "Presiona tecla... (Esc cancela)";
    }

    // Build available list
    m_availableList.clear();
    m_availableList.push_back({"zh_CN", "简体中文"});
    m_availableList.push_back({"en_US", "English"});
    m_availableList.push_back({"ja_JP", "日本語"});
    m_availableList.push_back({"ko_KR", "한국어"});
    m_availableList.push_back({"es_ES", "Español"});
}

void I18n::init() {
    m_currentCode = "zh_CN";

    // Ensure language.json exists in exe directory
    // Write the file with all built-in translations on first run
#ifdef _WIN32
    char exePath[MAX_PATH];
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
        char* s = strrchr(exePath, '\\');
        if (s) {
            *s = '\0';
            std::string jsonPath = std::string(exePath) + "\\language.json";
            m_jsonPath = jsonPath;
            if (!std::filesystem::exists(jsonPath)) {
                // First run: write default language.json
                save(jsonPath);
                dbgPrint("[i18n] Created language.json at %s\n", jsonPath.c_str());
            } else {
                // Load user customizations (merges over built-in defaults)
                load(jsonPath);
            }
        }
    }
#endif
}

void I18n::load(const std::string& path) {
    m_jsonPath = path;
    if (!std::filesystem::exists(path)) {
        save(path);
        return;
    }
    try {
        std::ifstream ifs(path);
        json j;
        ifs >> j;
        ifs.close();

        if (j.contains("current_language")) {
            m_currentCode = j["current_language"].get<std::string>();
        }

        // Load custom languages (merge over defaults)
        if (j.contains("languages") && j["languages"].is_object()) {
            for (auto& [code, langData] : j["languages"].items()) {
                if (code == "zh_CN") continue;  // zh_CN is always identity

                LanguageData& ld = m_languages[code];
                ld.code = code;
                if (langData.contains("name"))
                    ld.name = langData["name"].get<std::string>();
                if (langData.contains("translations") && langData["translations"].is_object()) {
                    for (auto& [key, val] : langData["translations"].items()) {
                        ld.translations[key] = val.get<std::string>();
                    }
                }

                // Add to available list if not present
                bool found = false;
                for (auto& p : m_availableList) {
                    if (p.first == code) { found = true; break; }
                }
                if (!found) {
                    m_availableList.push_back({code, ld.name});
                }
            }
        }
    } catch (const std::exception& e) {
        dbgPrint("[i18n] Failed to load language.json: %s\n", e.what());
    }
}

void I18n::save(const std::string& path) const {
    try {
        json j;
        j["current_language"] = m_currentCode;
        j["languages"] = json::object();

        for (auto& [code, ld] : m_languages) {
            if (code == "zh_CN") continue;  // Don't save identity language

            json langObj;
            langObj["name"] = ld.name;
            langObj["translations"] = json::object();
            for (auto& [key, val] : ld.translations) {
                langObj["translations"][key] = val;
            }
            j["languages"][code] = langObj;
        }

        std::ofstream ofs(path);
        ofs << j.dump(2);
        ofs.close();
    } catch (const std::exception& e) {
        dbgPrint("[i18n] Failed to save language.json: %s\n", e.what());
    }
}

void I18n::setLanguage(const std::string& code) {
    if (m_languages.count(code)) {
        m_currentCode = code;
    }
}

void I18n::setLanguage(Language lang) {
    switch (lang) {
        case Language::zh_CN: m_currentCode = "zh_CN"; break;
        case Language::en_US: m_currentCode = "en_US"; break;
        case Language::ja_JP: m_currentCode = "ja_JP"; break;
        case Language::ko_KR: m_currentCode = "ko_KR"; break;
        case Language::es_ES: m_currentCode = "es_ES"; break;
        default: m_currentCode = "zh_CN"; break;
    }
}

std::string I18n::currentLanguageName() const {
    for (auto& p : m_availableList) {
        if (p.first == m_currentCode) return p.second;
    }
    return m_currentCode;
}

const std::vector<std::pair<std::string, std::string>>& I18n::availableLanguages() const {
    return m_availableList;
}

const char* I18n::tr(const char* key) const {
    if (m_currentCode == "zh_CN" || !key) return key;

    auto it = m_languages.find(m_currentCode);
    if (it == m_languages.end()) return key;

    auto tit = it->second.translations.find(key);
    if (tit == it->second.translations.end()) return key;

    return tit->second.c_str();
}

std::string I18n::trs(const std::string& key) const {
    return std::string(tr(key.c_str()));
}

void I18n::addLanguage(const std::string& code, const std::string& name) {
    LanguageData& ld = m_languages[code];
    ld.code = code;
    ld.name = name;
    m_availableList.push_back({code, name});
}

void I18n::setTranslation(const std::string& langCode, const std::string& key, const std::string& value) {
    m_languages[langCode].translations[key] = value;
}

bool I18n::hasTranslation(const std::string& key) const {
    auto it = m_languages.find(m_currentCode);
    if (it == m_languages.end()) return false;
    return it->second.translations.count(key) > 0;
}
