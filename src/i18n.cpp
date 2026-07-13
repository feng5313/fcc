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
    }

    // Helper macro for concise translation tables
    // ---- English (en_US) ----
    {
        LanguageData& ld = m_languages["en_US"];
        ld.code = "en_US";
        ld.name = "English";
        auto& t = ld.translations;
        // Toasts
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
        t["删除失败"] = "Delete failed";
        t["不支持视频格式转换"] = "Video conversion not supported";
        t["无曲线可复制"] = "No curve to copy";
        t["剪贴板为空"] = "Clipboard empty";
        t["无曲线可剪切"] = "No curve to cut";
        t["已添加圆形"] = "Circle added";
        t["已添加曲线"] = "Curve added";
        t["无图片可保存"] = "No image to save";
        t["解码失败"] = "Decode failed";
        t["驻留模式: 开"] = "Resident: On";
        t["驻留模式: 关"] = "Resident: Off";
        t["滚轮: 缩放"] = "Wheel: Zoom";
        t["滚轮: 切换"] = "Wheel: Switch";
        // Common UI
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
        t["微风"] = "Wind";
        t["导航"] = "Navigation";
        t["视图"] = "View";
        t["编辑"] = "Edit";
        t["媒体"] = "Media";
        t["退出程序"] = "Exit";
        t["下一张"] = "Next";
        t["上一张"] = "Previous";
        t["旋转90度"] = "Rotate 90°";
        t["键鼠设置"] = "Key/Mouse";
        t["添加"] = "Add";
        t["删除"] = "Remove";
        t["按键中...(Esc取消)"] = "Press key... (Esc to cancel)";
        // Settings labels
        t["阴影开关"] = "Shadow";
        t["预加载数量"] = "Preload count";
        t["边距比例"] = "Fit margin";
        t["网格细分"] = "Mesh divisions";
        t["模糊半径"] = "Blur radius";
        t["不透明度"] = "Opacity";
        t["扩散范围"] = "Spread";
        t["信息栏时长(ms)"] = "Info bar (ms)";
        t["最小缩放"] = "Min scale";
        t["缩放速度"] = "Zoom speed";
        t["滚轮步进"] = "Wheel step";
        t["键盘步进"] = "Keyboard step";
        t["Ctrl缩放速度"] = "Ctrl zoom speed";
        t["动画时长"] = "Anim duration";
        t["点击阈值(ms)"] = "Click threshold (ms)";
        t["拖拽阈值"] = "Drag threshold";
        t["长按延迟(秒)"] = "Hold delay (s)";
        t["连续切图速率"] = "Repeat rate";
        t["JPEG质量"] = "JPEG quality";
        t["面板高度"] = "Panel height";
        t["柔体开关"] = "Soft body";
        t["重力加速度"] = "Gravity";
        t["物理帧率"] = "Physics FPS";
        t["物理缩放"] = "Physics scale";
        t["柔体质量"] = "Soft body mass";
        t["柔体网格"] = "Soft body mesh";
        t["约束迭代"] = "Constraint iter";
        t["阻尼比"] = "Damping";
        t["刚度"] = "Stiffness";
        t["弹簧刚度"] = "Spring K";
        t["穹顶高度"] = "Dome height";
        t["碰撞迭代"] = "Collision iter";
        t["布料开关"] = "Cloth";
        t["布料网格"] = "Cloth mesh";
        t["布料质量"] = "Cloth mass";
        t["布料阻尼"] = "Cloth damping";
        t["布料刚度"] = "Cloth stiffness";
        t["布料弹簧"] = "Cloth spring";
        t["布料拖拽惯性"] = "Cloth drag inertia";
        t["微风开关"] = "Wind";
        t["间隔最小(秒)"] = "Interval min (s)";
        t["间隔最大(秒)"] = "Interval max (s)";
        t["力度最小"] = "Force min";
        t["力度最大"] = "Force max";
        t["持续时间(秒)"] = "Duration (s)";
        t["方向"] = "Direction";
        t["插件开关"] = "Plugin switches";
        t["MPV视频插件"] = "MPV video plugin";
        t["OpenCV SR插件"] = "OpenCV SR plugin";
        t["已加载插件"] = "Loaded plugins";
        t["  无"] = "  None";
        t["插件由独立DLL提供，放于exe同目录plugins子目录"] = "Plugins are separate DLLs in the plugins subdirectory";
        t["设置改变即时生效，Esc关闭"] = "Changes apply instantly, Esc to close";
        t["垂直同步"] = "V-Sync";
        t["始终置顶"] = "Always on top";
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
        t["曲线已删除"] = "曲線を削除しました";
        t["所有曲线已删除"] = "全曲線を削除しました";
        t["暂停"] = "一時停止";
        t["播放"] = "再生";
        t["静音"] = "ミュート";
        t["删除失败"] = "削除失敗";
        t["不支持视频格式转换"] = "動画変換は未対応です";
        t["无曲线可复制"] = "コピーする曲線がありません";
        t["剪贴板为空"] = "クリップボードが空です";
        t["无曲线可剪切"] = "切り取る曲線がありません";
        t["已添加圆形"] = "円を追加しました";
        t["已添加曲线"] = "曲線を追加しました";
        t["无图片可保存"] = "保存する画像がありません";
        t["解码失败"] = "デコード失敗";
        t["驻留模式: 开"] = "常駐: オン";
        t["驻留模式: 关"] = "常駐: オフ";
        t["滚轮: 缩放"] = "ホイール: ズーム";
        t["滚轮: 切换"] = "ホイール: 切替";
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
        t["微风"] = "風";
        t["导航"] = "ナビ";
        t["视图"] = "ビュー";
        t["编辑"] = "編集";
        t["媒体"] = "メディア";
        t["退出程序"] = "終了";
        t["下一张"] = "次の画像";
        t["上一张"] = "前の画像";
        t["旋转90度"] = "90°回転";
        t["键鼠设置"] = "キー/マウス";
        t["添加"] = "追加";
        t["删除"] = "削除";
        t["按键中...(Esc取消)"] = "キー入力待ち... (Escで取消)";
        t["阴影开关"] = "影";
        t["预加载数量"] = "プリロード数";
        t["边距比例"] = "フィット余白";
        t["网格细分"] = "メッシュ分割";
        t["模糊半径"] = "ぼかし半径";
        t["不透明度"] = "不透明度";
        t["扩散范围"] = "拡散範囲";
        t["信息栏时长(ms)"] = "情報バー(ms)";
        t["最小缩放"] = "最小ズーム";
        t["缩放速度"] = "ズーム速度";
        t["滚轮步进"] = "ホイール幅";
        t["键盘步进"] = "キー幅";
        t["Ctrl缩放速度"] = "Ctrl ズーム速度";
        t["动画时长"] = "アニメ時間";
        t["点击阈值(ms)"] = "クリック閾値(ms)";
        t["拖拽阈值"] = "ドラッグ閾値";
        t["长按延迟(秒)"] = "長押し遅延(秒)";
        t["连续切图速率"] = "連続切替速率";
        t["JPEG质量"] = "JPEG品質";
        t["面板高度"] = "パネル高さ";
        t["柔体开关"] = "ソフトボディ";
        t["重力加速度"] = "重力";
        t["物理帧率"] = "物理FPS";
        t["物理缩放"] = "物理スケール";
        t["柔体质量"] = "ソフト質量";
        t["柔体网格"] = "ソフトメッシュ";
        t["约束迭代"] = "制約迭代";
        t["阻尼比"] = "ダンピング";
        t["刚度"] = "剛性";
        t["弹簧刚度"] = "スプリングK";
        t["穹顶高度"] = "ドーム高さ";
        t["碰撞迭代"] = "衝突迭代";
        t["布料开关"] = "クロス";
        t["布料网格"] = "クロスメッシュ";
        t["布料质量"] = "クロス質量";
        t["布料阻尼"] = "クロスダンピング";
        t["布料刚度"] = "クロス剛性";
        t["布料弹簧"] = "クロススプリング";
        t["布料拖拽惯性"] = "クロスドラッグ慣性";
        t["微风开关"] = "風";
        t["间隔最小(秒)"] = "間隔最小(秒)";
        t["间隔最大(秒)"] = "間隔最大(秒)";
        t["力度最小"] = "力 最小";
        t["力度最大"] = "力 最大";
        t["持续时间(秒)"] = "持続時間(秒)";
        t["方向"] = "方向";
        t["插件开关"] = "プラグイン切替";
        t["MPV视频插件"] = "MPV動画プラグイン";
        t["OpenCV SR插件"] = "OpenCV SRプラグイン";
        t["已加载插件"] = "読込済みプラグイン";
        t["  无"] = "  なし";
        t["插件由独立DLL提供，放于exe同目录plugins子目录"] = "プラグインは独立DLLで、pluginsサブディレクトリに配置";
        t["设置改变即时生效，Esc关闭"] = "変更は即時反映、Escで閉じる";
    }

    // ---- 한국어 (ko_KR) ----
    {
        LanguageData& ld = m_languages["ko_KR"];
        ld.code = "ko_KR";
        ld.name = "한국어";
        auto& t = ld.translations;
        t["已保存"] = "저장됨";
        t["已复制曲线"] = "곡선 복사됨";
        t["已剪切曲线"] = "곡선 잘림";
        t["已粘贴曲线"] = "곡선 붙여넣음";
        t["重做"] = "다시 실행";
        t["撤销"] = "실행 취소";
        t["软体编辑"] = "소프트 편집";
        t["右键拖拽"] = "우클릭 드래그";
        t["微风开"] = "바람: 켜짐";
        t["微风关"] = "바람: 꺼짐";
        t["曲线已删除"] = "곡선 삭제됨";
        t["所有曲线已删除"] = "모든 곡선 삭제됨";
        t["暂停"] = "일시정지";
        t["播放"] = "재생";
        t["静音"] = "음소거";
        t["删除失败"] = "삭제 실패";
        t["不支持视频格式转换"] = "동영상 변환 미지원";
        t["无曲线可复制"] = "복사할 곡선 없음";
        t["剪贴板为空"] = "클립보드 비어있음";
        t["无曲线可剪切"] = "잘라낼 곡선 없음";
        t["已添加圆形"] = "원 추가됨";
        t["已添加曲线"] = "곡선 추가됨";
        t["无图片可保存"] = "저장할 이미지 없음";
        t["解码失败"] = "디코딩 실패";
        t["驻留模式: 开"] = "상주: 켜짐";
        t["驻留模式: 关"] = "상주: 꺼짐";
        t["滚轮: 缩放"] = "휠: 확대";
        t["滚轮: 切换"] = "휠: 전환";
        t["设置"] = "설정";
        t["关闭"] = "닫기";
        t["语言"] = "언어";
        t["显示"] = "표시";
        t["缩放"] = "확대/축소";
        t["阴影"] = "그림자";
        t["交互"] = "상호작용";
        t["窗口"] = "창";
        t["插件"] = "플러그인";
        t["视频"] = "동영상";
        t["柔体"] = "소프트";
        t["布料"] = "천";
        t["物理"] = "물리";
        t["微风"] = "바람";
        t["导航"] = "탐색";
        t["视图"] = "보기";
        t["编辑"] = "편집";
        t["媒体"] = "미디어";
        t["退出程序"] = "종료";
        t["下一张"] = "다음";
        t["上一张"] = "이전";
        t["旋转90度"] = "90° 회전";
        t["键鼠设置"] = "키/마우스";
        t["添加"] = "추가";
        t["删除"] = "삭제";
        t["按键中...(Esc取消)"] = "키 입력 대기... (Esc 취소)";
        t["阴影开关"] = "그림자";
        t["预加载数量"] = "프리로드 수";
        t["边距比例"] = "맞춤 여백";
        t["网格细分"] = "메시 분할";
        t["模糊半径"] = "흐림 반경";
        t["不透明度"] = "불투명도";
        t["扩散范围"] = "확산 범위";
        t["信息栏时长(ms)"] = "정보바(ms)";
        t["柔体开关"] = "소프트 바디";
        t["重力加速度"] = "중력";
        t["微风开关"] = "바람";
        t["方向"] = "방향";
        t["插件开关"] = "플러그인 스위치";
        t["已加载插件"] = "로드된 플러그인";
        t["  无"] = "  없음";
        t["设置改变即时生效，Esc关闭"] = "변경 즉시 적용, Esc로 닫기";
    }

    // ---- Español (es_ES) ----
    {
        LanguageData& ld = m_languages["es_ES"];
        ld.code = "es_ES";
        ld.name = "Español";
        auto& t = ld.translations;
        t["已保存"] = "Guardado";
        t["已复制曲线"] = "Curva copiada";
        t["已剪切曲线"] = "Curva cortada";
        t["已粘贴曲线"] = "Curva pegada";
        t["重做"] = "Rehacer";
        t["撤销"] = "Deshacer";
        t["软体编辑"] = "Edición cuerpo blando";
        t["右键拖拽"] = "Arrastrar derecho";
        t["微风开"] = "Viento: On";
        t["微风关"] = "Viento: Off";
        t["曲线已删除"] = "Curva eliminada";
        t["所有曲线已删除"] = "Todas las curvas eliminadas";
        t["暂停"] = "Pausa";
        t["播放"] = "Reproducir";
        t["静音"] = "Silenciado";
        t["删除失败"] = "Error al eliminar";
        t["不支持视频格式转换"] = "Conversión de video no soportada";
        t["无曲线可复制"] = "Sin curva para copiar";
        t["剪贴板为空"] = "Portapapeles vacío";
        t["无曲线可剪切"] = "Sin curva para cortar";
        t["已添加圆形"] = "Círculo añadido";
        t["已添加曲线"] = "Curva añadida";
        t["无图片可保存"] = "Sin imagen para guardar";
        t["解码失败"] = "Decodificación fallida";
        t["驻留模式: 开"] = "Residente: On";
        t["驻留模式: 关"] = "Residente: Off";
        t["滚轮: 缩放"] = "Rueda: Zoom";
        t["滚轮: 切换"] = "Rueda: Cambiar";
        t["设置"] = "Configuración";
        t["关闭"] = "Cerrar";
        t["语言"] = "Idioma";
        t["显示"] = "Pantalla";
        t["缩放"] = "Zoom";
        t["阴影"] = "Sombra";
        t["交互"] = "Interacción";
        t["窗口"] = "Ventana";
        t["插件"] = "Plugins";
        t["视频"] = "Video";
        t["柔体"] = "Cuerpo blando";
        t["布料"] = "Tela";
        t["物理"] = "Física";
        t["微风"] = "Viento";
        t["导航"] = "Navegación";
        t["视图"] = "Vista";
        t["编辑"] = "Editar";
        t["媒体"] = "Media";
        t["退出程序"] = "Salir";
        t["下一张"] = "Siguiente";
        t["上一张"] = "Anterior";
        t["旋转90度"] = "Rotar 90°";
        t["键鼠设置"] = "Teclado/Ratón";
        t["添加"] = "Añadir";
        t["删除"] = "Quitar";
        t["按键中...(Esc取消)"] = "Pulsa tecla... (Esc cancela)";
        t["阴影开关"] = "Sombra";
        t["预加载数量"] = "Precarga";
        t["柔体开关"] = "Cuerpo blando";
        t["微风开关"] = "Viento";
        t["方向"] = "Dirección";
        t["已加载插件"] = "Plugins cargados";
        t["  无"] = "  Ninguno";
        t["设置改变即时生效，Esc关闭"] = "Cambios al instante, Esc para cerrar";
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
