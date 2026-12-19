# 数据格式版本化与兼容性改造 + 序号依赖排查完整报告

> 事务#2859 · 2026-11-25 · 调研范围：fcc.json 全局设置 / 特效持久化 .fcc.json（sidecar 及图片内嵌同构）/ 本项目特有 .fcc 图片格式（FCP）/ 全部持久化 JSON 落盘点
>
> 结论速览：**版本号记录与自动兼容框架已存在**（P7 设施，commit 090e8649f #1888），三类格式主链路已接通；本报告给出缺口补齐改造计划（P1~P5），并完成全部持久化数据**序号依赖**排查——真·序号跨记录引用仅 4 处，"全部改命名"属过度工程，精准改造清单与代价矩阵见 §6~§8。

---

## 1. 背景与目标

1. fcc.json 设置数据、各种特效的持久化 .json 数据、.fcc 图片格式需记录版本号；
2. 充分考虑今后格式变化的自动兼容性；
3. 排查持久化数据中的序号依赖，分析全部改成命名数据的代价。

---

## 2. 现状审计：三类格式版本机制已成

版本常量单一定义点：`src/compat.h`（inline constexpr，多目标免链接引用）。

### 2.1 fcc.json（全局设置）

| 项 | 现状 |
|---|---|
| 版本号 | 顶层 `config_version`（kConfigVersion=2；v0=无字段历史文件，v1=引入字段本身+update 节默认值，v2=update.auto_enabled 迁为静默后台自动更新默认开 #3550） |
| 写入 | settings_ui.cpp:960 `configToJson` 恒写当前版本；写回经 `settingsSaveNow` 合并循环落入 s_userSettings → fcc.json |
| 读取迁移 | settings_ui.cpp:2012 `compat::migrateConfigJson`（jsonToConfig 之前执行）；版本推进→settingsSave 置脏，经 500ms tick/退出 flush 落章；迁移失败(<0)原样保留不写回 |
| 未知键 | 全程保留（s_userSettings 全量写回）——旧版可回滚读取 |
| 周边路径 | 旧 icc.json→fcc.json 一次性迁移（1960-1965）；安装模式 LOCALAPPDATA 配置继承（1976-1991）；updater 按版本目录备份/回滚（updater.cpp:418-440）；selfinst 受控合并（磁盘版为底仅并入 particle.imports 缺失 ident 条目，self_installer_gui.inc:1720-1794）；局部版本键 sway.version/airwave.version=3 为域独立语义不进全局链 |

### 2.2 特效持久化 .fcc.json（sidecar）

- **内容**：ts / meta_version / rotation / flipH / vr_stereo_mode / curves（贝塞尔线框）/ physics（布料 sb*+风 wind*+空气波 airwave*）/ music_cover_label / particles（多 slot 粒子）/ ripple（水波）/ weather / adjust（编辑器调色）
- **版本号**：`meta_version`（kImageMetaVersion=1；v0=无字段）
- **写入**：curve.cpp `saveToJson` 恒写 meta_version；写策略=以磁盘现有 sidecar 为底合并，只覆盖本模块拥有的节，未知键（如 editor 的 adjust）不丢
- **读取**：统一入口 sidecarJsonAt（curve.cpp:1779）→ loadJsonBytes(bytes, **true**) → `compat::migrateImageMeta`——含 LRU 解析缓存、fpk 包内（安装/分享程序）、出厂图 res/.fcc_cache 回退（#2496 ts 新者胜）全部路径
- **撤销历史**：undo/redo 已拆独立 `.fcc.history.json`（#2558）；一次性旧档迁移 migrateUndoRedoToHistoryFile（curve.cpp:2597，磁盘现有优先）
- **内嵌同构**：JPEG 自定义 APP2 段 `"FCCmeta\0"`+JSON / PNG tEXt `keyword="fcc-meta"`（image_meta.cpp，多段拆分按序合并）；FCP metadata.json 内嵌 sidecar 内容
- **同构四通道**：sidecar 文件 / JPEG APP2 / PNG tEXt / FCP 内嵌，共用同一 meta_version 语义

### 2.3 .fcc 图片格式（FCP = ZIP 容器）

容器结构：mimetype（"image/x-fcp"，首位 STORED）/ stack.xml / data/ 图层 webp|avif / metadata.json / metadata/manifest.json + metadata/data/N / Thumbnails/256px WebP

| 项 | 现状 |
|---|---|
| 版本号 | ① stack.xml 根元素 `<image fcc_version="N">`（缺失/损坏=按 v1）；② metadata.json `format_version`；③ manifest.json `version=1`（用户元数据清单） |
| 写入 | saveFcpFile: fcp_format.cpp:1600-1602 fcc_version / 1736-1745 stampFcpMetadataFormatVersion（失败原样透传）/ 1747-1776 用户元数据条目；writeFcpMetadata: 2003-2005 |
| 读取 | parseFcp: 602-606 stackXmlFccVersion + fcpReadOnly 只读降级告警 |
| 高版本守卫 | 未知更高版本→只读：编辑器只读打开+写功能禁用（editor.cpp:2092-2094/3610、editor_ui.cpp UI 禁用+tooltip）、看图模式元数据烘焙拒写（writeFcpMetadata:1987-2002）、转码降级日志（image_save.cpp:420-424）、RPC readOnly 上报（editor_rpc.cpp:408） |
| 图层属性 | fcc_type/visibility/locked/curves/vector/vstyle/adjust/adjust_mask/layer_id/mask_invert/anim（anim_frame/idx/frame_dur/frame_interp）等 fcc_* 系列 |
| 兼容旧档 | 无 manifest=无用户元数据（旧 fcp 容错）；Krita top-down 图层顺序自动探测反转 |

### 2.4 迁移框架与测试

- compat::Step 链三铁律：不删未知键（旧版可回滚）、幂等、步骤失败→整体失败+json 原样保留（不写损坏数据）；migrateWithChain 错误码 -1/-2/-3；未来版本（fromVer>链尾）原样返回不降级
- kSteps={0→1: update 节默认值}；kMetaSteps={0→1: 恒等落章}
- 单测 tests/compat/compat_tests.cpp（540 行，cl 直编）：A 配置链（v0→v1/未知键保留/局部 version 不动/幂等/损坏容错/失败回滚/链完整性/未来版本）/ B 元数据 / C FCP（stack.xml 解析矩阵/只读判定/format_version 落章/真实 ZIP fixture v0|v1|future99）/ D Lua API 声明 / E 状态
- Lua API 版本（kLuaApiVersion=3 + `-- fcc-api: >=N [<=M]` 脚本头声明）同框架管理

---

## 3. 审计发现的缺口（改造对象）

| # | 缺口 | 位置 | 影响 |
|---|---|---|---|
| G1 | 内嵌元数据读路径 raw 解析不过 migrateImageMeta | curve.cpp:3510（音乐内嵌封面）/3530-3563（embedded 解析）/3606-3674（普通图 JPEG/PNG readMeta、.fcc loadFcpMetadata） | 当前 v1 恒等步无实害；未来 v2+ 到来即漏迁移，违背"四通道同构迁移"契约 |
| G2 | 缩略图/CPU 效果链 sidecar 读取 raw | fx_cpu.cpp:638-666 loadSidecarRoot | 同上（消费 adjust/rotation/flipH） |
| G3 | 编辑器读 adjust raw | editor.cpp:3579 经 readSidecarFccJson | 同上（share/image_save 为复制语义无问题） |
| G4 | manifest.json version 写而不校验 | fcp_format.cpp:82-98 写 /102-129 读 | 未来条目结构变化无守卫 |
| G5 | 小文件无版本号 | .fcc.history.json{ts,undo,redo}（派生可弃）/ panel_snap.json（面板布局）/ .fcc_cache 目录级 fcc.json（sortMode/sortAscending 两键） | 分级决策见 §4-P3 |
| G6 | 迁移编写规范文档缺失 + 内嵌路径无单测 | compat.h 头注释引用 docs/pay.md §4.7 **不存在**；compat_tests 无 APP2/tEXt fixture | SOP 未落盘，版本推进流程无凭据 |

其余已达标项：fpk_index.json 自带 v 字段不符拒载重建✅；particle-imports.json 旧文件读时即删（记录已迁 fcc.json particle.imports）✅；sway_entities.json/burst.json 为物理审计 dump（temp）非用户数据✅；shellext 缩略图只读 sidecar mtime 不解析内容✅。

---

## 4. 改造计划（P1~P5，纯增量，不动已验证主链路）

**P1 读路径收口（消灭 G1/G2/G3，核心）**
- 原则升级为"**凡解析必过 migrate**"。最优落点：image_meta::readMeta / readMetaFromMemory 返回前统一 `compat::migrateImageMeta`（单点收口，改动最小，未来新消费端自动获得迁移）；fx_cpu loadSidecarRoot 与 curve.cpp 两处内嵌解析同法；readSidecarFccJson 保持 raw（复制语义正确），仅其解析型调用方（editor adjust）单独 migrate

**P2 manifest 版本校验（消灭 G4）**
- parseMetadataItemsFromZip 读 version：>当前已知→日志告警+跳过条目解析（数据不丢，条目原样留在 ZIP 内）；=1/缺失→现行容错解析

**P3 小文件分级版本化（G5）**
- .fcc.history.json：派生数据（源=sidecar 编辑），**不加版本**，声明"结构变化时静默弃档重建"
- panel_snap.json / .fcc_cache 目录级 fcc.json：加 `"version":1` 顶键（写恒 stamped、读缺失=v1 容错+未知键保留，与主框架同构，各 ~10 行）

**P4 版本推进 SOP 落盘（消灭 G6 文档缺失）**
- 把"迁移步骤编写规范"（三铁律+步骤模板+何时 bump+只读降级策略+release-checklist 挂钩）写成本文档 §9（或独立维护），替换 compat.h 头注释失效引用

**P5 测试矩阵扩展**
- tests/compat 追加：带 FCCmeta APP2 的 JPEG fixture、带 fcc-meta tEXt 的 PNG fixture（验证 P1 收口后 v0→迁移→v1）、manifest version 守卫用例、panel_snap/目录级版本键用例；release-checklist.md 增补版本兼容勾验项

**风险**：P1 触碰 curve.cpp/fx_cpu.cpp 内嵌读取热路径——migrateImageMeta 为纯内存 JSON 变换（v1 恒等），无 IO 无格式变化，风险极低。

---

## 5. 序号依赖排查（全部持久化数据盘点，14 处）

### A. 真·序号跨记录引用（4 处——改造有实际收益）

| # | 位置 | 依赖详情 | 破坏场景 |
|---|---|---|---|
| A1 | FCP 用户元数据 manifest.json `file="data/N"`（fcp_format.cpp:91/121-122 写读配对） | 条目按**数组索引**引用 data/N 文件 | 中间增删条目→后续 N 全部前移；格式演进重排即断链 |
| A2 | `fcc_curves`↔`fcc_vstyle` **位置配对**（fcp_format.h:265-272） | 样式串按位置序与曲线串"一一对应，缺项取默认" | 删曲线/重排→样式**静默错位**（无报错画面错） |
| A3 | 帧级元数据 `frame=N`→fcc_anim_idx（fcp_format.cpp:93/1757） | manifest 条目按**帧序号**归属动画帧 | 删帧/插帧/重排→帧级元数据挂错帧 |
| A4 | particle imports `model` 序号（particle_import.cpp:570/649） | 模型组序号=由同一 FBX 源+确定性分组算法派生（#2432 贴图组在前） | 导入算法重分组→序号漂移；**name 已并行双存**（649 行写 {model,name}）可回退 |

### B. 序号=语义本质（5 处——**不该改**，改了丢语义）

- fcc_anim_idx=时间轴播放顺序（fcp_anim_player 时间轴即数据）
- 图层 stack.xml 元素顺序=Z 序
- undo/redo 栈序=历史顺序（.fcc.history.json）
- eq.gains[10]=ISO 标准十频段域序（config.h EQ_BAND_COUNT）
- curve anchors[[x,y]…] 点序=曲线几何形状

### C. 存储序+UI 列表序（4 处——无跨记录引用，改命名零收益）

- particles 多 slot 数组：每 slot 一个 ParticleSettings 自包含无跨引用；水波 slot 按 type 签名查找非序号（particle_ui.h:356）；currentSlot_/slotEmitterGroups_ 为运行期索引（删 slot 重排+钳制容错）
- weather/ocean 自定义预设数组：已带 name、autoPresetName 自动命名去重（weather_system.cpp:555-608）
- particle.custom_presets：按 selectedTypeName 去重
- 播放列表：内存态无持久化

### D. 已是命名/稳定标识（✅ 无需动）

keybinds 按 action 名（用户 JSON 与默认按名合并、旧默认组合按名整组迁移——本项目命名数据典范，keybind_system.cpp:543-720）；maskLinks/fcc_adjust_mask 按 **histId 稳定数字 ID**（#2749：editor.cpp:509-526 编解码、editor.h:115"存 histId 非索引"、加载悬空 id 过滤 editor.cpp:2507-2513）；panel_snap 按面板名；weather/ripple/physics/adjust 全命名键对象；fxcurvemask Slot 由曲线 objectKind 字段映射（fx_curve_mask.cpp:85-86）；fpk paths.idx 按 name 查找；manifest 条目自身带用户可见 name。

---

## 6. "全部改成命名数据"的代价分析

**结论：全部改=过度工程。** B 类 5 处改命名丢语义；C 类 4 处无跨引用收益边际；真值得改的只有 A 类 4 处。

### 6.1 代价矩阵（A 类）

| 维度 | A1 manifest 命名化 | A2 vstyle 配对重构 | A3 frame 稳定化 | A4 model 名字回退 |
|---|---|---|---|---|
| 体积 | file="data/0"→"data/<名>"：+10~50B/条目（需 sanitize：UTF-8、`\/:*?"<>|` 转义） | **≈持平或略降**（两属性合一省重复属性名） | 数字→字符串：+3~10B/条 | **零变化**（name 已存） |
| 兼容 | fcc_version bump+迁移链；读旧(N)写新(命名)双格式期 | 同左（读旧分开两串按位配对→迁移合并格式） | 同左 | **零格式变化**（读端序号 miss 时按 name 查模型组） |
| 代码 | ~120 行（sanitize+双格式读+迁移步+单测） | ~200 行（parseFccVStyle/parseFccCurves 合并+编辑器写侧+旧档迁移） | ~150 行（帧稳定 id 生成/引用/迁移） | ~25 行 |
| 风险 | XML 属性转义（可复用 fcc_curves 现有转义器） | 编辑器/看图侧双端解析口径回归 | 帧管理 UI 联动 | 极低 |

### 6.2 最大隐性代价：发布协调（A1/A2/A3 共用一个容器版本）

FCP 写新格式→**旧版 fcc 立即对该文件只读降级**（P7 只读守卫拒写"未来版本"）——分享程序发给旧版用户=不能编辑。两种策略：

- **写旧读新（推荐）**：读端支持新旧两种格式，写端维持旧格式直至最低支持版本淘汰，淘汰节点一次性切写——零用户感知，代价是收益延迟兑现
- 大版本节点切写：配合 release-checklist 宣布最低支持版本

### 6.3 设计原则：**稳定 ID 优先于纯名字**

#2749 已实践 histId（uint32 稳定身份）优于名字——名字可改可重复（用户重命名即断链）。A 类改造推荐：

- manifest 条目加自增 `id` 字段（名字做显示+回退）
- frame 引用改帧图层 layer_id
- vstyle 配对改"**每曲线携带自己的样式**"——平行结构消除，配对依赖直接消失
- A4 恰好证明双存回退链天然成立（序号+name）

---

## 7. 落地建议（优先级）

1. **P0 顺手改（纯增益零风险）**：A4 imports 读端加 name 回退（~25 行，无格式变化）
2. **P1 必改**：A2 vstyle/curves 配对消除（删曲线/重排是用户高频操作，静默错位是现实 bug 温床）
3. **P2 建议改**：A1+A3 manifest 条目 id 化+frame 稳定引用（FCP **单次 bump 一并做**避免多次版本跳动，配"写旧读新"发布策略）
4. **不做**：B/C/D 类共 13 处

合计实施代价约 **500 行代码+300 行单测+1 次 fcc_version bump+双格式读迁移**，全部在既有 P7 compat 框架内闭环，无需新设施。

---

## 8. 兼容性行为契约（今后格式变化时自动兼容的机制，本报告确立）

1. **旧数据新版读（向后兼容）**：版本推断（缺失/损坏容错）→迁移链逐级升级→落章；未知键永不丢失；失败回滚保留原文件
2. **新数据旧版读（向前兼容）**：FCP 只读降级（写禁用+用户可见提示）；config/meta 原样返回不破坏
3. **版本变更流程（SOP）**：改结构时 bump compat.h 单一定义点常量→kSteps/kMetaSteps 追加一步（三铁律）→追加 fixture→单测红绿→release-checklist 勾验

---

## 9. 附录：关键代码位置索引

| 主题 | 文件:行 |
|---|---|
| 版本常量/迁移链 | src/compat.h:29-35,42-75；src/compat.cpp（267 行） |
| fcc.json 写/读迁移 | src/settings_ui.cpp:948-960,1998-2015 |
| sidecar 统一读入口 | src/curve.cpp:1779-1810（sidecarJsonAt→loadJsonBytes(,true)）、1858（sidecarJsonForImage 出厂回退） |
| sidecar 写/版本落章 | src/curve.cpp:2270-2310（saveToJson）、2215-2232（particlesListFromJson 水波剥离） |
| history 拆档迁移 | src/curve.cpp:2555-2614（saveHistoryJson/migrateUndoRedoToHistoryFile） |
| 内嵌元数据读写 | src/image_meta.h/cpp（APP2 FCCmeta\0 / tEXt fcc-meta，多段拆分）；src/curve.cpp:3400-3425(saveToMetadata)、3467-3674(load 内嵌优先级) |
| FCP 版本写/读/守卫 | src/fcp_format.cpp:600-615,1600-1602,1736-1745,1987-2005 |
| 用户元数据 manifest | src/fcp_format.cpp:74-129（serialize/parse）、1747-1776（打包） |
| 图层稳定 ID（#2749） | src/editor.cpp:509-526,2183-2513；src/fcp_format.h:239-249 |
| vstyle/curves 位置配对 | src/fcp_format.h:251-278；src/fcp_format.cpp:688-705,1222+ |
| imports model+name 双存 | src/particle/particle_import.cpp:570-649 |
| particles slot | src/particle/particle_ui.h:71-758（运行期 slot 机制）；src/curve.cpp:2215 |
| keybinds 命名迁移 | src/keybind_system.cpp:543-720 |
| 单测 | tests/compat/compat_tests.cpp + fixtures(fcc_json_v0/v1, meta_v0/v1, fcp_v0/v1/future99) |

## 10. 落地实施记录（#2859 需求3，2026-11-25）

按 §4 P1~P5 + §7 优先级全部实施完毕，**全部零 fcc_version bump**（纯增量读写端增强，旧版读者零破坏）：

| 项 | 实施 | 文件:位置 |
|---|---|---|
| G1 内嵌读收口 | `image_meta::migrateJsonString`（解析→migrateImageMeta→推进才dump，未变/失败/损坏/"{}"原样）；curve.cpp 四处消费端组合（音乐封面 readMetaFromMemory、普通图 readMeta、出厂图 fcc_embedded、.fcc loadFcpMetadata） | src/image_meta.h:28-33、src/compat.cpp:271-291（image_meta节）、src/curve.cpp（4处调用） |
| G2 缩略图效果链 | loadSidecarRoot 两条路径（sidecar文件/.fcc内嵌）解析后过 migrateImageMeta | src/fx_cpu.cpp:638-680 |
| G3 编辑器 adjust 写侧落章 | saveAdjustDataForPath 读入即迁移→合并写回（v0 旧档被触碰即补 meta_version） | src/photo_editor/editor.cpp:5520-5526 |
| G4 manifest 版本守卫 | kFcpManifestVersion=1（compat.h 单一定义点）；读端 version>支持值→告警跳过条目（数据留 ZIP 不破坏） | src/compat.h:34-37、src/fcp_format.cpp（serializeManifest+parseMetadataItemsFromZip） |
| G5 小文件版本化 | panel_snap.json / 目录级 .fcc_cache/fcc.json 写侧落章 `"version":1`（缺失/损坏才写，未来版本不降级；读端 value 容错=旧档 v1） | src/panel_snap.cpp、src/image_list.cpp |
| G6 SOP 引用落盘 | compat.h/cpp、editor.cpp/h、fcp_format.h 中 7 处失效 `docs/pay.md §4.7` 引用 → 本文档 §8 | 各文件头/注释 |
| A4 imports 模型回退 | ImportItem{model,name,**tex**}：tex=模型组键（贴图名/@solidN键，与引擎 Grp.key 一一对应）随 fcc.json + mtp items 持久化；引擎 appendGroup **tex 键优先**（命中=与索引同语义但抗分组重排漂移）、序号兜底、旧档纯序号；merge 钳制 variant=0 防越界回归 | src/particle/particle_import.cpp（结构体/读写/mtp/向导）、src/particle/particle_registry.cpp（Item 解析+appendGroup） |
| A1 manifest 稳定 id | FcpMetadataItem.id：旧档解析按条目序补 0..N-1（与旧 data/N 命名**连续**，重存不改名）；新增条目取 max+1；`file="data/<id>"` 自包含引用（旧版读者按 file 值定位不受影响）；saveFcpFile 侧 id 规范化+data 文件名按 id（增删/重排不再全链前移，ZIP 重打包未动条目字节不变） | src/fcp_format.h（struct）、src/fcp_format.cpp（serialize/parse/打包） |
| A3 frame 稳定引用 | FcpMetadataItem.frameLayer=帧图层 histId（#2749 稳定身份，插帧/重排不漂移）；saveFcpFile 合入帧条目时填 l.layerId；两处消费端（parseFcp 分发、editor 加载分发）**frameLayer 优先**、frame 序号回退；未声明=0 走序号（旧档）；旧版读者忽略该键 | src/fcp_format.cpp（合并+分发）、src/photo_editor/editor.cpp（分发） |
| A2 vstyle 配对消除 | **样式token内嵌曲线串**：`encodeVStyleToken`="S"+formatFccVStyle 转义（';'→'_'、','→'-'，字段非负无损）；写侧 fillFcpLayerInfo 曲线段尾追加 token（**fcc_vstyle 属性双写**——旧版位置配对保持正确，旧版重存也不丢样式）；读端（editor 加载、renderer viewerVectorData）token 优先、缺 token/解码失败回退位置配对；token 无逗号→**旧版解析器静默跳过不产坏点**；parseFccCurvesAttr 捕获 token（无效曲线丢弃时 token 同步丢弃保持对齐） | src/fcp_str.h（声明）、src/compat.cpp（实现）、src/photo_editor/editor.cpp（写+读）、src/renderer.cpp（读） |
| P5 可测性拆分 | 纯字符串编解码（FcpVectorStyle + parseFccCurvesAttr/parseFccVStyleAttr/formatFccVStyle/token 编解码）自 fcp_format.cpp 迁至 compat.cpp、声明拆 src/fcp_str.h（fcp_format.h 重导出，消费者零改动，**零 CMakeLists 变更**）；image_meta::migrateJsonString 实现同置 compat.cpp——**依赖隔离**：image_meta.cpp 被编入 mpv 插件保持零 nlohmann 依赖，迁移逻辑集中 compat.cpp（lua/mpv 插件链接安全） | src/fcp_str.h(新)、src/compat.cpp、src/fcp_format.h/cpp、src/image_meta.h/cpp |
| P5 测试矩阵 | compat_tests 154→**206 断言全绿**：F 组（token roundtrip/转义安全契约/旧版口径逐点一致/token 对齐/无效曲线同步丢弃/宽松容错）+ G 组（migrateJsonString v0 落章/v1 字节不变/空壳/损坏/未来版本原样）+ T34 manifest 常量契约 | tests/compat/compat_tests.cpp、tests/compat/README.md |

**兼容性矩阵（本次改造后）**

| 场景 | 行为 |
|---|---|
| 新版读旧档（v0 sidecar/无 id manifest/无 token 曲线/无 tex imports） | 迁移/补号/位置配对/序号兜底——与改造前逐字节等价 |
| 旧版读新档 | fcc_curves 多出无逗号 token→静默跳过（锚点不变）；manifest 多出 id/frame_layer 键→忽略（file 自包含仍可定位）；imports 多出 tex 键→忽略（model 序号仍有效）；fcc_vstyle 属性双写→位置配对仍正确 |
| 旧版重存新档 | 样式经 fcc_vstyle 位置配对保留（token 丢失无害，新版下次保存重嵌）；manifest id 丢失无害（重解析补号） |
| 未来版本 manifest(version=2)/fcc_version=99 | 守卫拒载条目/只读降级（数据不丢） |

**发布协调**：本次零 bump——无需版本窗口策略；A1/A3/A2 的"写新读新"已是默认行为（旧版读者兼容由双写+自包含引用保证），将来若停止双写 fcc_vstyle 或改 file 命名规则，再启用 §6.2 版本窗口策略。

（完）



