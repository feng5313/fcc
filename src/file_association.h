// ============================================================================
// fcc — 系统文件关联注册（Windows）
// 参考 7-Zip (RegistryAssociations.cpp) 的实现方式
// ============================================================================
#pragma once
#include <string>
#include <vector>

// 获取 fcc.exe 的完整路径
std::string getFccExePath();

// 扩展名类别
enum class AssocCategory {
    Image,
    Video,
    Music
};

// 获取某类别下所有支持的扩展名
const std::vector<std::string>& getAllSupportedExts();
const std::vector<std::string>& getImageExts();
const std::vector<std::string>& getVideoExts();
const std::vector<std::string>& getMusicExts();

// 获取扩展名的类别
AssocCategory getExtCategory(const std::string& ext);

// 获取扩展名对应的 ProgID (如 "fcc.image")
std::string getExtProgId(const std::string& ext);

// 查询某扩展名当前是否关联到 fcc（检查 HKCU\Software\Classes\.ext 默认值）
bool isExtAssociatedWithFcc(const std::string& ext);

// 注册单个扩展名关联到 fcc
void registerOneExtension(const std::string& exePath, const std::string& ext);

// 取消单个扩展名关联
void unregisterOneExtension(const std::string& ext);

// 清理旧版残留（icc.* ProgID、MuiCache 英文名等），并刷新关联：
// FriendlyAppName=应用名；ProgID 类型名=「JPG 文件」等（按后缀区分，避免资源管理器类型列全是应用名）。
// 一次性执行：完成后写入标记，后续启动不再后台触碰文件关联 / 广播壳刷新。
void cleanupLegacyAssociations();

// 同步补全尚未关联的扩展名（已关联则跳过；无新增不刷壳）。供「自动」启动路径调用。
void ensureFileAssociations(const std::string& exePath, bool includeVideoMusic);

// 注册/取消右键上下文菜单（"用 fcc 打开"）
// 注册到所有支持的媒体文件类型上
void registerContextMenu(const std::string& exePath);
void unregisterContextMenu();
bool isContextMenuRegistered();

// ---- 批量操作（内部遍历，异步执行）----
// 注册所有图片/视频/音乐扩展名
void registerImageFileAssociationsAsync(const std::string& exePath);
void registerVideoFileAssociationsAsync(const std::string& exePath);
void registerMusicFileAssociationsAsync(const std::string& exePath);
void unregisterImageFileAssociationsAsync();
void unregisterVideoFileAssociationsAsync();
void unregisterMusicFileAssociationsAsync();
