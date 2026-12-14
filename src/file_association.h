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

// 注册单个扩展名关联到 fcc（写入顺序铁律：ProgID键树→.ext默认→UC/UCL ProgId先Hash后）
// interactive=true: 闭环重写重试后仍被 Windows 判为非 fcc 的该项，打开「设置→默认应用」
// 对应条目页引导用户点选（兜底，正常情况闭环已修好，不再必弹）
void registerOneExtension(const std::string& exePath, const std::string& ext,
                          bool interactive = false);

// 取消单个扩展名关联
void unregisterOneExtension(const std::string& ext);

// ---- 插件格式自动系统默认关联 (#2940) ----
// host API register_system_association 的主体侧实现（ext 由插件传入，主体零
// 格式知识）：门控全部内聚于此——
//   1) 「自动」总开关(association.auto_associate)关闭 → 跳过；
//   2) 该扩展名被用户在设置页显式取消过(markExtUserDeclined) → 跳过；
//   3) 已是 fcc 默认(isExtAssociatedWithFcc) → 幂等跳过不重写 UserChoice；
//   通过则走 registerOneExtension 同链（含 UserChoice+Hash 正式设默认 +
//   闭环权威复查，非交互不弹设置页）。与设置页勾选完全同链，勾选态自动一致。
// 返回：0=失败/参数空 1=本次新设为默认 2=已是 fcc 默认(幂等)
//       3=跳过(「自动」关或用户已取消过)。任意线程可调(内部串行化)。
int registerPluginFormatSystemDefault(const std::string& ext);

// 用户意愿标记(#2940)：设置页插件组格式勾选/取消时调用——取消=记录
// (此后插件重载自动关联永久让路，直至手动勾回)；勾回=清除。ext 带点/
// 不带点均可。存 HKCU\Software\FanSeeSee\AssocUserDeclined（项目自有
// 状态键族，同 LegacyAssocCleanupVer），静态格式不经此路径（行为不变）。
void markExtUserDeclined(const std::string& ext, bool declined);
bool isExtUserDeclined(const std::string& ext);

// 安装程序/CLI 用：整批一次性写入 + 整批一次壳广播 + 闭环校验（权威 COM 复查发现的
// 被系统自愈项自动重写重试）。返回闭环后仍未生效的项数；本函数不弹设置页。
int registerExtensionsForInstall(const std::string& exePath,
                                 const std::vector<std::string>& exts);

// 兜底引导：权威复查(=COM QueryCurrentDefault)统计生效默认≠fcc.* 的项，有则打开
// 「设置→默认应用」总页一次引导用户点选。应先走闭环重写，只剩真残余时才调。
// 返回需确认项数。exts 元素带点或不带点均可。
int guideDefaultAppsForPending(const std::vector<std::string>& exts);

// 清理旧版残留（icc.* ProgID、MuiCache 英文名等），并刷新关联：
// FriendlyAppName=应用名；ProgID 类型名=「JPG 文件」等（按后缀区分，避免资源管理器类型列全是应用名）。
// 一次性执行：完成后写入标记，后续启动不再后台触碰文件关联 / 广播壳刷新。
void cleanupLegacyAssociations();

// 非安装版判定（风主令）：仅安装程序版(isInstallerMode — 向导关联选项页/静默
// 安装承担关联)与已安装布局(exe 目录含卸载器/安装清单)允许写关联；开发树/
// 便携裸 exe 一律 false — 所有注册路径底层拦截，UI 关联区块隐藏。
// UI 显示门控与底层写入门控共用此单一判据。
bool assocSetupAllowed();

// 同步补全尚未关联的扩展名（已关联则跳过；无新增不刷壳）。供「自动」启动路径调用。
void ensureFileAssociations(const std::string& exePath, bool includeVideoMusic);

// 注册/取消右键上下文菜单（"用 fcc 打开"）
// 注册到所有支持的媒体文件类型上
void registerContextMenu(const std::string& exePath);
void unregisterContextMenu();
bool isContextMenuRegistered();

// ---- 批量操作（内部遍历，异步执行）----
// 注册所有图片/视频/音乐扩展名
// interactive=true: 闭环校验(权威复查+被系统自愈项自动重写重试)后仍有残余 → 打开
// 「设置→默认应用」总页一次引导用户点选；非交互路同样闭环修复但不弹页
void registerImageFileAssociationsAsync(const std::string& exePath, bool interactive = false);
void registerVideoFileAssociationsAsync(const std::string& exePath, bool interactive = false);
void registerMusicFileAssociationsAsync(const std::string& exePath, bool interactive = false);
void unregisterImageFileAssociationsAsync();
void unregisterVideoFileAssociationsAsync();
void unregisterMusicFileAssociationsAsync();

// ---- 资源管理器缩略图 Shell 扩展 (FccThumb.dll) ----
// 状态: HKLM/HKCU CLSID InprocServer32 + .glb shellex 关联同时存在。
// (#3435风主令) dirUtf8 非空: 额外要求 InprocServer32 指向该目录的
// FccThumb.dll — 覆盖安装(同 CLSID 同路径, dll 覆盖更新不改注册信息)
// 据此幂等判定, 免重复注册/UAC 二次弹窗; 换目录重装(指向别处)=false。
bool isShellThumbExtRegistered(const std::string& dirUtf8 = {});
// 注册/注销（提升 regsvr32 → HKLM 优先; 拒绝 UAC 回退进程内 HKCU）。
// dirUtf8 空 = 当前 exe 目录; 安装向导传安装目录。
bool registerShellThumbExt(const std::string& dirUtf8 = "");
bool unregisterShellThumbExt(const std::string& dirUtf8 = "");
// CLI 分发: fcc.exe --thumb-ext-register/--thumb-ext-unregister "<dll>"
// (UAC 提升副本内执行)。命中返回 true 并写 *rc; main 早期调用后应立即退出。
bool tryThumbExtCli(int argc, char** argv, int* rc);
