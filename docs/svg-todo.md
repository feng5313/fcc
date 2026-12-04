# SVG 特性支持差距清单（svg-todo）

> 需求 #15372（风主令）：fcc 格式矢量图必须**完全支持 SVG 的所有特性并实现对等转换**。
> 本文件记录**当前尚不支持的 SVG 特性及其编辑功能**，按优先级给出实现方案与涉及文件。
> 开发阶段（#15376 风主令）：无需兼容老数据，格式可直接演化。

## 1. 现状架构

| 环节 | 位置 | 说明 |
|---|---|---|
| SVG 解析 | `src/image_decoder.cpp`（nanosvg `3rd/nanosvg.h`） | `nsvgParseSvgSource`→`NSVGimage`；栅格化像素档 + `svgExtractVectors` 矢量档 |
| 矢量提取 | `svgExtractVectors`（image_decoder.cpp） | 三次贝塞尔自适应细分（容差 0.25px）→ Catmull-Rom 锚点（尖角=重复锚点）；渐变取**首尾 stop**；嵌套子路径→`hole` 反相；填充/描边拆两条曲线 |
| 看图登记 | `svgCacheViewerLayers`（image_decoder.cpp） | SVG→虚拟 FCP 单一矢量层（`fcc_curves` A2 token 自携样式），走与 .fcc 矢量层相同的 GPU 叠加链 |
| 编辑加载 | `editorLoadSvgVector`（editor.cpp） | SvgVectorDoc→单一矢量 Layer（文档绘制序=曲线遮盖序） |
| fcc 序列化 | `src/fcp_str.h` + `src/compat.cpp` | `FcpVectorStyle` ⇄ `fcc_vstyle` 串 / A2 token（`S` 前缀转义内嵌 `fcc_curves`）；锚点串 `[R:][I:][O:]x,y[,p];...|...` |
| 矢量渲染 | `src/photo_editor/editor_vector.cpp` + shader | 覆盖光栅化（解析 AA）+ vectorShadePass（双端色渐变）+ 画笔 dab 边线 |
| SVG 导出 | `editorBuildSvgDocument`/`editorSaveSvg`（editor.cpp） | 矢量层→`<path>` M/L/Z；纯色/2-stop 渐变；像素层→PNG data URI |

nanosvg 解析边界（决定导入上限）：支持 `svg/g/path/rect/circle/ellipse/line/polyline/polygon`、
`defs` 内 `linearGradient/radialGradient/stop/style`（简单 CSS 类选择器）、paint/opacity/dash/cap/join/
miterlimit/fill-rule/paint-order/transform 属性。**不解析** `text/image/use/symbol/clipPath/mask/pattern/
filter/marker/switch/SMIL 动画`。NSVGshape 已保留 dash/cap/join/miter/fillRule/paintOrder，NSVGgradient
已保留全部 stops/spread/fx-fy —— 但 fcc 提取层未消费（丢弃）。

## 2. 特性支持矩阵

图例：✅对等 ⚠️近似（有损/降级） ❌丢弃 ｜ 列含义：**导入**=SVG→fcc；**存储**=fcc 文档持久化；
**编辑**=编辑器可改；**导出**=fcc→SVG；**显示**=看图/编辑渲染还原度。

### 2.1 文档结构 / 坐标
| 特性 | 导入 | 存储 | 编辑 | 导出 | 显示 | 备注 |
|---|---|---|---|---|---|---|
| width/height/viewBox（96dpi px 换算） | ✅ | ✅ | — | ✅ | ✅ | 解码器画布上限 4096（超限降采样，非 SVG 语义） |
| preserveAspectRatio meet/slice | ⚠️ | ⚠️ | — | ⚠️ | ⚠️ | nanosvg 按 viewBox 均匀缩放，slice 裁剪语义未区分 |
| 单位 px/pt/pc/mm/cm/in/% | ✅ | — | — | ✅ | ✅ | nanosvg convertLength；em/ex 依赖字体度量未换算 |
| 嵌套 `<svg>`（局部 viewBox/x/y） | ❌ | ❌ | ❌ | ❌ | ❌ | T-S1，P3 |
| `<g>` 属性继承（transform/opacity/paint） | ✅展平 | ✅合并 | — | ⚠️展平还原 | ✅ | transform 展平进几何+线宽；嵌套结构导出为单层 g |
| `<defs>` gradient/style | ✅ | ✅(id→旁路) | ⚠️间接 | ✅ | ✅ | 其余 defs 元素见下 |
| `<style>` CSS（类选择器/元素 style 属性） | ⚠️简单类 | ❌原文丢 | ❌ | ❌重建内联 | ⚠️ | T-S7，P2：原文旁路保留+往返还原；级联选择器不支持 |
| `switch`/条件处理 | ❌忽略整支 | ❌ | ❌ | ❌ | ❌ | P3 |
| `title/desc/metadata` 文档元信息 | ❌丢弃 | ✅可映射 fcp 元数据条目 | ✅(文本条目) | ❌ | — | T-S9，P3（容器通道现成） |
| `<a>` 超链接包裹 | ❌(子内容仍解析) | ❌href 丢 | ❌ | ❌ | ✅子内容 | P4 href 旁路还原即可，无编辑意义 |
| `script`/事件 handler | ❌安全忽略 | — | — | — | — | 不计划（安全） |

### 2.2 图形元素
| 特性 | 导入 | 存储 | 编辑 | 导出 | 显示 | 备注 |
|---|---|---|---|---|---|---|
| `path` d 全命令(M L H V C S Q T A Z) | ⚠️细分折线锚点 | ⚠️锚点(0.25px 容差) | ✅锚点拖拽(无把手) | ✅C 贝塞尔(crAnchorsToSvgPath, T34c<1e-12; 开放端镜像外推同采样器口径) | ✅Catmull-Rom | X1/T-E1 **已落地**(Phase B); rect 4角=圆角等价锚点(rectCornerBezierAnchors); 未编辑走原文逐字节通道 |
| `rect`(rx/ry 圆角) | ✅→path | ✅ | ✅ | ⚠️(圆角已展平为 path，非 rect 标签) | ✅ | T-E2，P2：旁路还原 rect 原形 |
| `circle`/`ellipse` | ✅→path(4 段贝塞尔细分) | ✅ | ✅锚点编辑 | ⚠️折线 | ✅ | 同上旁路可还原圆/椭圆精确标签（编辑变形后自动降级 path） |
| `line`/`polyline`/`polygon` | ✅ | ✅ | ✅ | ✅直线段(直边判定→精确) | ✅ | 对等 |
| `text`/`tspan`(字体全家) | ✅独立XML扫描器→文本层(#3041 S2b: 属性映射+继承栈/viewBox+transform换算/实体解码/渐变引用fillRef旁路) | ✅fcc 文本层结构 | ✅(文本层可编辑) | ✅`<text>`/多行`<tspan>`(画布px定位/text-anchor/字体族 size weight italic letter-spacing/fill+opacity/转义, Phase B) | ⚠️编辑=烘焙近似(middle/end锚行起点=锚点); 看图无文本通道 | X9+G5 **双向对等已落地**(#3041); 近似见 §5 |
| `textPath`(路径排版) | ❌ | ❌ | ❌ | ❌ | ❌ | P2（依赖 text 基础，曲化降级方案） |
| `image`(href/preserveAspectRatio) | ✅href解码→像素层内嵌化(#3041: data URI base64/相对路径+decodeMemory, 双线性重采样+pAR meet/slice/stretch落位; 看图=像素图层) | ✅像素层 | ✅ | ✅像素层→PNG URI 内嵌(导出方向已对等) | ✅ | **T-G6 已落地**(#3041); transform旋转/翻转四角bbox近似 §5 |
| `use`+`symbol`(模板展开/局部 viewBox) | ✅解引用展开为副本曲线(渲染模型重写+递归嵌套/环检测/symbol viewBox缩放; fcc-use旁路→srcXml=原use元素, 编辑后降级副本) | ✅副本曲线(+sibling组耦合) | ✅锚点(组级耦合) | ✅(未编辑=原文逐字节; 编辑=副本path重生成) | ✅ | **T-G7 已落地**(#3041); use组多曲线同源耦合见 §5 |
| `marker`(marker-start/mid/end) | ❌描边无箭头 | ❌ | ❌ | ❌ | ⚠️缺箭头视觉 | P2：defs marker 展开为独立曲线（transform 对齐端点/切线） |

### 2.3 Paint：填充与描边
| 特性 | 导入 | 存储 | 编辑 | 导出 | 显示 | 备注 |
|---|---|---|---|---|---|---|
| fill 纯色 + fill-opacity(×shape opacity) | ✅ | ✅c1=c2 | ✅渐变面板 | ✅hex+fill-opacity | ✅ | 对等 |
| `currentColor`/`color` 属性 | ❌(解析失败→无填充) | ❌ | ❌ | ❌ | ❌ | T-P2，P1：解析 color 继承链替换 currentColor |
| `fill=none`/`stroke=none` | ✅ | ✅(size=0/fill=0) | ✅ | ✅ | ✅ | 对等（#15276 根修后默认无描边） |
| linearGradient 端点/units/gradientTransform | ✅(inv(xform) 还原参数→px; **bbox 型裸小数已修**: nanosvg 收尾归一 PERCENT, da9e0d23e) | ⚠️双端 p[] | ✅渐变轴拖拽 | ✅userSpaceOnUse 还原(旋转与锚点同口径保距实测) | ✅ | 对等部分(bbox 型像素档渲染同受益) |
| linearGradient **多 stop** | ❌取首尾(中间丢) | ❌→**A4 stops 旁路(本事务)** | ❌编辑 UI 缺 | ❌→导出还原待做 | ⚠️双端近似 | **T-P3，P0**：§3.1 核心项；stop>2 色相转折丢失 |
| radialGradient cx/cy/r/units/transform | ✅圆心+半径端点(bbox 型裸小数同已修, 实测 cx175/cy55/r38 精确) | ⚠️双端 p[] | ✅ | ✅(r=|g1-g0|) | ✅ | 对等部分 |
| radialGradient **焦点 fx/fy** | ❌焦点→圆心 | ❌→旁路 | ❌ | ❌→旁路还原待做 | ⚠️无焦点偏移视觉差 | T-P4，P0 随旁路；渲染焦点=shader 改造(P1) |
| gradient **spreadMethod**(pad/reflect/repeat) | ❌丢弃(nanosvg 已解析) | ❌→旁路 | ❌ | ❌→旁路还原待做 | ⚠️恒 pad 近似 | T-P3b，P0 旁路；reflect/repeat 渲染=P2 shader |
| stroke 渐变(线性/径向) | ⚠️两端色均值单色+max alpha | ❌渐变语义丢 | ❌边线渐变编辑缺 | ❌还原待做 | ⚠️单色近似 | T-P5，P1：dab 沿弧取色渲染；旁路先保无损往返 |
| `pattern` 平铺填充(patternTransform/嵌套内容/tile) | ⚠️引用形状无填充(重写剥离不误渲染; 原文旁路往返保真 #3041) | ✅旁路 | ❌ | ✅(未编辑逐字节) | ❌该形状缺填充 | T-P6，P2：子内容离屏渲染成 tile→fcc pattern 层；旁路先保往返 |
| fill-rule nonzero/evenodd | ✅evenodd 嵌套: 文档序+严格 bbox 深度奇偶(外→孔→岛正确, Phase B 修复 nanosvg addPath 头插逆序判定); nonzero 缠绕数未区分 | ⚠️inverted 标志→**旁路补 fillRule** | ❌切换 UI 缺 | ✅同 d 串 subpath+fill-rule="evenodd"(实测合并) | ⚠️覆盖光栅化=even-odd(自交 nonzero 区域观感差) | T-P7，P1：nonzero↔evenodd 区分与缠绕数渲染=P2; bbox 近似错位孔风险见 §5 |
| paint-order(fill;stroke / stroke;fill) | ❌固定先填后描(nanosvg 已解析) | ❌→旁路 | ❌ | ❌→旁路还原待做 | ⚠️次序固定视觉差(粗描边盖填充) | T-P8，P0 旁路；渲染次序=P1(曲线 pass 内交换 shade/dab 顺序) |
| stroke-width(含 transform 缩放) | ✅ | ✅st.size | ✅线宽编辑 | ✅ | ✅ | 对等（上限 size≤100 是 fcc 画笔约束，T-X5b） |
| `vector-effect: non-scaling-stroke` | ❌(随 transform 缩放) | ❌ | ❌ | ❌ | ⚠️缩放观感差 | P3：旁路标记+显示口径 |
| stroke-dasharray/dashoffset(奇数镜像语义) | ❌丢弃(nanosvg 已解析≤8 段) | ❌→旁路 | ❌编辑 UI 缺 | ❌→旁路还原待做 | ⚠️实线渲染(虚线丢失) | **T-P10，P1**：旁路已含；渲染=dab 弧长参数化按 dash 周期跳段(可精确,见 §3.3) |
| stroke-linecap butt/round/square | ❌固定 round(nanosvg 已解析) | ❌→旁路 | ❌选择 UI 缺 | ❌→旁路还原待做 | ⚠️round 观感(butt/square 端头差半圆/方延) | T-P11，P1：端点 dab 补形(方延=沿切线方 dab) |
| stroke-linejoin miter/bevel + miterlimit | ❌固定 round(nanosvg 已解析) | ❌→旁路 | ❌ | ❌→旁路还原待做 | ⚠️round 观感(尖角外延差) | T-P12，P1：miter=交点方 dab/bevel=扇形跳过 |
| opacity(元素/组，继承合并) | ✅shape×g 合并 | ✅st.opacity/层 opacity | ✅ | ✅g opacity+fill/stroke-opacity | ✅ | 对等 |
| mix-blend-mode(SVG2)/isolation | ❌不解析(恒 normal) | ❌→旁路 | ❌ | ❌→旁路待做 | ⚠️normal 近似 | P2：fcc 图层混合模式映射 multiply/screen 等 |

### 2.4 裁剪 / 蒙版 / 滤镜 / 合成
| 特性 | 导入 | 存储 | 编辑 | 导出 | 显示 | 备注 |
|---|---|---|---|---|---|---|
| `clipPath`(路径集/clip-rule/units/transform) | ✅→fcc curve-mask 链(#3041: clip形状按引用元素坐标链/clipPathUnits实例化→isMaskLayer曲线层; 渲染重写剥离=不再误渲染clip内容) | ✅曲线蒙版链+srcXml旁路 | ⚠️(蒙版曲线可编辑) | ✅(曲线srcXml含clip-path属性原文+文档级旁路) | ⚠️渲染不裁剪(fcc蒙版=编辑范围语义, 降级) | **T-C1 已落地(映射+往返)**; 渲染硬裁剪=P2 todo |
| `mask`(luminance/alpha+子内容) | ✅原文旁路无损往返(文档级sourceXml; 重写剥离不误渲染) | ✅旁路 | ❌ | ✅(未编辑逐字节) | ⚠️缺蒙版 | T-C2，P2：子内容离屏渲染→fcc alpha mask 层；luminance↔alpha 语义换算 |
| `filter`(feGaussianBlur/feDropShadow/feOffset/feBlend/feColorMatrix/feComponentTransfer/feComposite/feFlood/feMerge/feMorphology…) | ✅原文旁路无损往返(文档级sourceXml; 重写剥离) | ✅旁路 | ❌面板未映射(fcc adjust≈colorMatrix 子集) | ✅(未编辑逐字节) | ⚠️无滤镜观感 | T-C3，P2：常见模糊/阴影映射 fcc_adjust/GPU 滤镜链；其余旁路无损往返兜底；`filter=none`/引用无效当前恰好不受影响 |
| `clip-path`/`mask`/`filter` 引用无效 id | ⚠️按 none 处理(SVG 规范如此)✅ | — | — | — | ✅ | 对等 |

### 2.5 动画 / 交互（SVG 动态特性）— **风主#15385：必须支持**（P3→P1）
| 特性 | 导入 | 存储 | 编辑 | 导出 | 显示 | 备注 |
|---|---|---|---|---|---|---|
| SMIL `animate`（属性动画: d/颜色/宽窄/渐变等, begin/dur/repeatCount/repeatDur/keyTimes/keySplines/calcMode） | ⚠️静态基础值; 动画结构旁路待做 | ❌→待做动画表 | ❌时间轴UI缺 | ⚠️sourceXml未编辑逐字节还原已覆盖 | ❌静态 | **T-A1，P1**：独立 SMIL 解析器(nanosvg 不支持)→`SvgAnimTrack`表, 见 §3.5 |
| SMIL `animateTransform`（translate/scale/rotate/skewX/skewY additive/accumulate） | ⚠️同上 | ❌→待做 | ❌ | ⚠️同 sourceXml | ❌静态 | P1 随 A1：曲线级 transform 动画=显示链逐帧变换叠加(编辑器 offset/缩放已有通道) |
| SMIL `set`（离散值切换） | ⚠️同上 | ❌→待做 | ❌ | ⚠️同上 | ❌静态 | P1 随 A1（calcMode=discrete 特例） |
| SMIL `animateMotion`（沿 path 运动） | ❌ | ❌→待做 | ❌ | ⚠️同上 | ❌ | P2 |
| CSS animation/transition（@keyframes + animation-*） | ❌style 只提取 paint 类属性 | ❌→待做(@keyframes 解析) | ❌ | ⚠️同上 | ❌静态 | P2：nanosvg style 通道扩展或独立 CSS 子解析器 |
| `cursor`/导航元数据 | ❌ | — | — | — | — | P4 不计划 |

动画无损往返现状：文档级 `sourceXml`（#3037 已实现旁路通道）保证"导入未编辑→导出逐字节还原"，
动画原文不丢；**动态显示与动画编辑**为剩余缺口（§3.5）。

### 2.6 fcc 侧 → SVG 导出方向缺口（编辑→导出对等）
| fcc 特性 | 导出现状 | 缺口与方案 | 优先级 |
|---|---|---|---|
| **X1 Catmull-Rom 平滑曲线** | ✅ `svgPathBody`→`crAnchorsToSvgPath` 输出 `C` 贝塞尔(centripetal 精确等价, T34c<1e-12; 闭合环回段/开放端镜像外推/零长段=尖角与采样器同口径) | rect 锚点走 rectCornerBezierAnchors 圆角等价; 尖角=重复锚点退化 | ✅完成(Phase B) |
| X2 isRect 直角线框 | L 直线 ✅ | 对等 | — |
| X3 curveInverted 挖孔 | ✅并入上一填充 path d 串+fill-rule="evenodd"(实测双 subpath 合并); 导入判定=文档序嵌套深度奇偶(Phase B 修复) | 孤立孔(无宿主填充)导出 fill=none——SVG 语义正确退化; 孔中岛=独立实体曲线(深度偶数)视觉等价 | ✅完成 |
| X4 curveOpen 开放曲线 | fill=none+stroke ✅ | 对等；CR→C 后同样适用 | P0 随 X1 |
| X5 边线画笔模型(shape 喷枪/粉笔、hardness、压感 size/opacity 调制) | 丢失：导出 uniform stroke+round | SVG 无变宽/纹理描边标准（SVG2 stroke-path 未普及）。方案：复杂边线**轮廓化**为填充多边形(expand dab→polygon)或整层 PNG 内联；简单圆形硬边=现状 stroke ✅ | P2 |
| X6 gradMode=2 角度渐变(conic) | linear 端点近似 ❌视觉差 | SVG/SVG2 无 conic（CSS 有）。方案：扇形多段线性逼近或 PNG 内联；导出加注释属性 `fcc:conic` 旁路自识别 | P2 |
| X7 fcc 图层组(页/帧 groupHidden)/页面(fcc_page)/动画帧 | 只遍历可见顶层展平，页/帧语义丢失 | `<g>` 按页/帧分组+自定义属性 `fcc-page/fcc-anim-frame`；动画→SMIL 或逐帧 `<switch>` | P2 |
| X8 fcc_adjust 调光调色/滤镜/美颜、mask/蒙版链接、反相 mask 层 | ❌未处理(mask 层 pixels 直出无裁剪、adjust 不生效) | adjust→CSS filter(colorMatrix/brightness 组合)近似；mask 曲线→clipPath 导出；P2 PNG 内联合成兜底(所见即所得) | P1-P2 |
| **X9 文本层** | ✅`<text>`/多行`<tspan>`(画布px定位/text-anchor↔textAlign/字体族 size weight italic letter-spacing/fill+opacity/svgXmlEsc 转义; 无 lines 回退 box+baseline) | 曲化选项(text→path 保外观无字体依赖)待做 | ✅导出完成(Phase B) |
| X10 像素层 scale 翻转(scaleX<0)/旋转 | ✅翻转→translate(offset+镜像轴 w/h)+scale(-1,1) image x=0(Phase B); 旋转仍待 | rotate(...)补全；preserveAspectRatio 由内嵌 URI 恒拉伸(图像已烘焙) ✅ | ⚠️翻转完成/旋转待做 |
| X11 fcc 元数据条目(音频/文本/binary) | ❌不导出 | `<metadata>`/`<desc>` fcc 命名空间旁路（容器通道现成）；音频无 SVG 等价→旁路属性 data URI | P3 |
| X12 粒子特效/warp 等扩展层 | ❌丢 | PNG 内联合成近似(所见即所得) | P2 |
| X13 编辑过(旁路失效)曲线的往返保真 | — | 旁路 d 带脏标记：锚点被编辑→丢弃旁路、走 CR→C 生成；未编辑→原文还原(逐字节对等) | P0 随旁路 |

## 3. 核心实现方案（本事务起动的架构）

### 3.1 SVG 语义旁路 + 对等转换主线（P0）
**原则**：fcc 矢量模型（CR 锚点+画笔+双端渐变）保持为**可编辑主模型**；SVG 原生语义以
**旁路字段**完整存入 fcc 文档（`FcpVectorStyle` A4 扩展段 + 曲线 `D` token 原始 d/元素串），
渲染按主模型近似降级显示，导出 SVG 时**优先还原旁路原文**（未编辑=逐字节对等；已编辑=CR→C
贝塞尔+新样式字段重生成）。

- A4 扩展段（`fcp_str.h`/`compat.cpp`，开发阶段新格式无需旧兼容）：
  `stops[n,off,r,g,b,a...]`、径向焦点 `fx,fy`(归一化)、`spread`(pad/reflect/repeat)、
  `fillRule`(nonzero/evenodd)、`lineCap/lineJoin/miterLimit`、`dash[≤8]+dashOffset`(非负归一)、
  `paintOrder`、stroke 渐变 stops 全表。
- `D` token（曲线尾随，与 A2 `S` token 同机制）：原始 `<path d>`/元素 XML 片段 + 脏标记；
  编辑锚点即置脏（Phase B editor.cpp）。
- **CR→三次贝塞尔导出**（X1）：每弧 `P_i→P_{i+1}`：
  `C1 = P_i + (P_{i+1}-P_{i-1})/6`，`C2 = P_{i+1} - (P_{i+2}-P_i)/6`（uniform CR 精确等价；
  centripetal CR 需按 knot 参数化推导同型公式——实现时对照 `curve.cpp::catmullRom` 数值验证）。
- 导出还原顺序：旁路原文 →（脏）主模型重生成；fill/stroke/opacity/transform/g 分组语义合成。

### 3.2 SVG text ↔ fcc 文本层（P0，G5/X9）
- **导入(✅ #3041 S2b)**: 独立 XML 扫描器(svgScanTextImages)提取 `<text>/<tspan>`(nanosvg 不支持文本),
  按文档序生成文本层(复用 `fcc_textboxes` 结构 editor_text),映射属性: x/y→锚点、font-size/family/weight/
  style/anchor↔textAlign/letter-spacing/填充 paint(纯色; 渐变引用入 fillRef 旁路+主模型降级 stop 均值色)。
  继承栈(font/fill/opacity 沿 g 链)+容器 transform 链+viewBox 视口换算(与曲线档同口径); tspan 多值坐标
  取首值, 无定位续段并入前项; text-decoration 旁路。复杂属性(tPath/direction)降级跳过。
- **导出**: 文本层→`<text>`+属性回写(X9 Phase B); 字体缺失风险选项=曲化（依赖 freetype glyph→path，已内置）。

### 3.3 虚线渲染（P1，T-P10）
边线 dab 链已弧长参数化（`strokeComputeDabsCore` 间距状态机）——按 dash pattern 累计弧长做
`mod` 通断跳段即可精确渲染 butt cap；round/square cap 组合端点补形。无 shader 改动。

### 3.4 渲染显示扩展（P1-P2，需 shader）
- 多 stop 渐变：`vectorShadePass` 双端插值→stop 数组（常量缓冲/纹理查表），线性按 t、径向按 r、
  conic 不受影响；reflect/repeat spread=t 折叠。
- paint-order：曲线 pass 内 shade/dab 次序交换。
- nonzero：覆盖光栅化累加带方向缠绕数（当前 even-odd 口径）。

### 3.5 SMIL/CSS 动画支持与对等转换（P1，风主#15385）
nanosvg 完全不解析动画元素，需**独立轻量解析器**（image_decoder.cpp，与 svgPreScanShapes
同源技术）：

1. **解析**：扫描 `<animate>/<animateTransform>/<set>/<animateMotion>`（含 defs 内跳过、
   嵌套时间容器 `<animation>` SVG2 可选）——提取：`href`/同父 target 元素关联（id→shape/曲线
   映射复用 §3.1 预扫描配对）、`attributeName`、`values/from/to/by`、`dur/begin/end`、
   `repeatCount/repeatDur`、`keyTimes`、`keySplines`、`calcMode`(linear/discrete/spline/paced)、
   `additive/accumulate`(transform)。存入 `SvgVectorDoc.animTracks`（新增表）+ fcc 序列化
   （曲线样式 token 或文档级条目，Phase B 定载体）。
2. **显示**：看图/编辑矢量链逐帧按文档时间求值激活属性——覆盖光栅化/边线 dab 参数与颜色
   随插值变化（编辑器侧 vectorDisplayRT 已按显示比例重光栅化，动画=属性源逐帧刷新，帧率
   走现有动画帧播放体系节奏）。transform 动画走图层 offset/变换通道合成。
3. **导出**：未编辑 → `sourceXml` 逐字节还原（已具备）；编辑过 → 按 animTracks 重生成
   SMIL 元素（属性名/时间轴保真，被改过的 target 引用同步重写）。
4. **编辑功能缺口（本表即 todo）**：时间轴编辑 UI（关键帧列表/时长/重复/插值曲线）、
   动画 target 选择、additive 叠加预览——编辑器完全未具备，Phase B+ 专项。

### 3.6 Phase A（#3037 已落地）实现清单
- `SvgVecCurve`/`SvgVectorDoc`：旁路字段全量（fillStops/strokeStops/fx fy/spread/fillRule/
  cap/join/miter/paintOrder/dash/dashOff/srcXml/siblingOfPrev/sourceXml）。
- `svgExtractVectors`：nanosvg 原生属性提取 + **元素原文预扫描配对**（id 优先/文档序兜底，
  defs/注释跳过、display=none 过滤）；多 stop >16 等距采样保首尾；负 dashoffset 周期归一。
- `FcpVectorStyle` A4 段 12-25 + `D` token（百分编码）编解码（fcp_str.h/compat.cpp），
  svg 段按位含 sibling；非负编码契约(fx+8)保 A2 转义无损。**单测 T34a/T34b 全过(234/0)**。
- `svgCacheViewerLayers`：看图虚拟 FCP 层透传全部旁路（A2 token + D token）。
- 渲染显示仍为主模型近似（双端渐变/实线/round cap）——新特性显示在 Phase C（§3.4）。

### 3.7 S2b（#3041）导入方向实现清单
- **渲染模型重写**（`svgRewriteRender`，image_decoder.cpp）：`<use>` 解引用展开为副本
  `<g transform>`（useXform·translate·scale·translate(-vb)，symbol viewBox 缩放；递归/环检测/深度 8），
  原文以 `fcc-use` 百分编码旁路于包装 g；clipPath/mask/pattern/filter/marker/symbol(非defs)/title/desc/
  metadata/script 整支剥离（nanosvg 误渲染缺口根修）。重写解析失败保守回退原图。
- **text 导入**（`svgScanTextImages`）：独立 XML 扫描器（继承栈/transform 链/viewBox 视口换算与 nanosvg
  同口径/实体解码/多值取首/续段并入）；`SvgVectorDoc.textItems` → editorLoadSvgVector 消费生成文本层
  （`fcc_textboxes` 同构， bakeTextItems 烘焙；it.x=锚点/it.y=基线−0.8em/w=0+wrapMode=1）。
- **use 展开配对**：svgPreScanShapes 下降遍历重写（根修 #3037 预扫描不进 g/无深度匹配的序错位缺陷）；
  use 组曲线 srcXml=原 use 元素（首条承载+组内 sibling 耦合）；firstShapeIdx 供 text/image 层序。
- **image 导入**：href（data URI base64/urldecode、相对路径按文件目录）→ decodeMemory → 双线性重采样
  按目标矩形内嵌化（pAR meet/slice/stretch；transform 四角 bbox）→ 编辑=像素层（offset 直摆 scale=1）、
  看图=FcpLayerRaw 像素图层（文档序底/顶落位）。
- **clipPath 映射**：clip 定义扫描入 `clipDefs`；配对 shape 引用 → `svgClipGeom` mini-svg 展开（引用元素
  坐标链/userSpaceOnUse 沿 root 视口；objectBoundingBox 以 NSVG bounds 为基准）→ `clipRefs` 曲线 →
  editor 建 `isMaskLayer` 曲线层链（curve-mask 语义；渲染不硬裁剪=降级 §5.1）；.fcc 往返载入侧
  isCurve 判定纳入 mask+curves（同时根修既有曲线蒙版往返丢锚点缺口）。
- **mask/filter/pattern**：文档级 sourceXml 旁路往返保真 + 重写剥离（不误渲染）；显示降级待 Phase C。

### 3.8 Phase B（#3037 已落地, 提交 9c18fe9b8 + da9e0d23e）实现清单
- **未编辑逐字节往返**：`EditorContext.svgSourceRaw/svgSourceSig`（editor.h）+ `svgStackSignature`
  （图层矢量=layerVectorSignature/像素=8字节步块哈希/文本项/opacity/offset/visible/name, FNV 混合）;
  `editorBuildSvgDocument` 头部签名一致→直出 sourceRaw(含注释/顺序/动画原文)。实测 fc /b 无差异。
- **CR→C 导出(X1)**：`svgPathBody(out,a,cw,ch,close,isRect)`→`crAnchorsToSvgPath`(svg_geom);
  rect 4角=rectCornerBezierAnchors、非4角=直线+中点、开放端镜像外推同 curve.cpp 采样口径。
- **挖孔(X3)**：导入改文档序嵌套深度奇偶判定(image_decoder.cpp docOrder+depth); 导出 inv 曲线并入
  上一条 fill d 串+fill-rule="evenodd"; 三层孔中岛实测(外+孔合并、岛独立实体)。
- **text/tspan 导出(X9)**、**像素层翻转(X10)**、`svgXmlEsc` 转义。
- **nanosvg bbox 渐变坐标归一**(3rd/nanosvg.h): 端点换算/旋转保距实测通过。
- **Phase B 剩余**（§4 B 行）：编辑层 VectorStyle A4 透传、D token 脏标记→旁路重生成(X13)、
  stops/dash/cap/join/miter/paintOrder/fx/spread **导出还原**（实测重生成导出 dash 丢失、cap 固定
  round）、.fcc 持久化载体定稿、像素层旋转导出。

## 4. 实施路线与冲突协调

| 阶段 | 内容 | 文件 | 状态 |
|---|---|---|---|
| **A**（本事务，#3036 冲突区外） | todo 文档；`SvgVecCurve/SvgVectorDoc` 扩展完整语义提取（stops/fx fy/spread/fillRule/dash/cap/join/miter/paintOrder/stroke 渐变/元素原文）；`FcpVectorStyle` A4+`D` token 编解码；`svgCacheViewerLayers` 透传；原始元素 XML 预扫描器 | `docs/svg-todo.md`、`src/image_decoder.h/cpp`、`src/fcp_str.h`、`src/compat.cpp`、tests/compat | ✅ 完成(单测234/0) |
| **B**（✅部分落地 9c18fe9b8 + da9e0d23e） | 已落地：sourceXml 未编辑逐字节往返(raw+栈签名通道)、CR→C 导出(X1, T34c<1e-12)、挖孔改**文档序嵌套深度奇偶**(修复 nanosvg addPath 头插逆序致 evenodd 判定失效; 支持孔中岛; X3)、text/tspan 导出(X9)、像素层翻转(X10)、rect 角贝塞尔、**nanosvg objectBoundingBox 裸小数坐标归一 PERCENT**(渐变端点按 bbox 精确换算+旋转保距实测)。剩余：`Layer::VectorStyle` A4 扩展经编辑层透传(现仅看图链)、编辑脏标记→旁路重生成(X13)、stops/dash/cap/join/paint-order/fx 导出还原、.fcc 持久化载体定稿 | `src/photo_editor/editor.h/cpp`、`src/image_decoder.cpp`、`3rd/nanosvg.h` | ⌛剩余 |
| **C**（后续事务） | **SMIL/CSS 动画解析+显示+编辑UI(§3.5, 风主#15385)**；渲染链多 stop/spread/paint-order/nonzero；虚线 dab 通断；cap/join 端点补形；pattern/mask/use/image/filter；图层页/帧导出分组 | image_decoder.cpp、editor_vector.cpp、shader、editor_text.cpp、editor_ui.cpp | ⌛ |

## 5. 已知近似与限制备忘
- nanosvg viewBox/单位换算固定 dpi=96 px（与 decodeSVG 同口径）；`em/ex` 单位依赖字体度量未实现。
- 画布上限 4096（解码降采样）；SVG 大于此者像素档降采样、矢量档锚点仍按原坐标归一化（显示无损、像素档降质）。
- `svgExtractVectors` 的 hole 判定=文档序+严格 bbox **嵌套深度奇偶**(外→孔→岛正确, Phase B 修复 nanosvg addPath 头插链序逆序缺陷)；仍属 bbox 近似非拓扑——bbox 交叠但不嵌套的路径、自交复杂路径挖孔误判风险（T-P7 一并解决）。
- nanosvg objectBoundingBox 渐变裸小数(`x1="0" x2="1"` 规范比例)原被当 px 直用, 已在 `3rd/nanosvg.h` nsvg__parseGradient 收尾归一 PERCENT(da9e0d23e); `%` 写法与显式 userSpaceOnUse 不受影响。
- 描边宽度 fcc 画笔上限 100px；SVG 超宽描边 clamp（X5b）。
- `stroke-dashoffset` 负值按周期归一化非负存储（dash 周期 mod 语义等价）。
- A2/A4 token 转义约定：串内非负数、`;`→`_`、`,`→`-`；旁路 d/XML 串须防呆替换 `|`/`;`（SVG d 语法字符集不含二者）。

### 5.1 S2b(#3041) 已知近似与限制备忘
- **text 显示近似**: text-anchor=middle/end 的编辑器显示=行起点置于锚点(layoutTextItem w=0 无宽度
  量测); 导出按 it.x+text-anchor 正确回写。逐字坐标列表(x="10 20 30")取首值; 无定位 tspan 续段并入
  前项(无字体度量不可推排); xml:space 空白折叠近似; text 内样式切换(tspan 续段)忽略。
- **text 渐变填充**: 主模型=stop 均值色降级(TextItem 无渐变); fillRef 引用串旁路, 未编辑往返无损。
- **看图侧 text**: FcpLayerRaw 无 textboxes 通道 → 看图渲染不含文本(仅编辑模式显示); 缩略图同理。
- **image**: transform 旋转/翻转按四角包围盒落位(无旋转烘焙); href 相对路径=按 SVG 文件目录解析
  (无 base 语义); 重采样=双线性; 目标矩形>4096 跳过。use 引用 image 尚未展开(罕见组合)。
- **use+symbol**: 副本曲线与源 symbol 引用解耦(编辑后=独立 path 组); fcc-use 旁路=组内曲线 sibling
  耦合(任一锚点编辑→导出整组重生成); use 无 width/height 时取 symbol viewBox 原尺寸(规范 100% 语义
  需视口参照, 罕见); 嵌套展开深度上限 8。
- **clipPath**: fcc 蒙版=编辑范围语义, 渲染不硬裁剪(显示降级); clipPathUnits=objectBoundingBox 以
  NSVGshape 画布包围盒为基准(元素自带 transform 时与规范用户空间 bbox 略偏); clip-rule=nonzero 显示
  按覆盖光栅化 even-odd 口径; 编辑过(签名失效)导出=clip 语义丢失(蒙版层跳过导出), 未编辑=srcXml+
  文档级原文逐字节保真。
- **mask/filter/pattern**: 重写剥离(不误渲染) + 文档级 sourceXml 旁路无损往返; 显示降级待 Phase C。
- **层序近似**: text/image 层相对曲线层仅二分(全前=底/否则顶), 与曲线交错的精确文档序需逐元素建层。
- **clip 实例共享**: 同一 clipPath + 同一引用坐标链(objectBoundingBox 另按元素 bounds 区分)去重为
  **单个**蒙版层, 由全部被裁曲线共享(`clipRefs` 实例序 = `SvgVecCurve.clipRefIdx`)。逐曲线→蒙版层的
  `maskLinks` 精确绑定(同层内部分曲线受裁)待 Phase C; 当前=蒙版层独立存在(不参与像素合成, 显示不裁剪)。
- **颜色 alpha 口径**: `nsvg__parseColor` 只打包 RGB(NSVG_RGB r低字节), **不含 alpha**(高位 0);
  nanosvg 侧在 `shape->fill.color |= fillOpacity*255 << 24` 才写入。文本/蒙版侧透明度一律取
  fill-opacity×opacity 累积链, 不得从 parseColor 高位读(否则实心色被误判全透明)。

### 5.2 S2b(#3041) 验收与遗留风险(收口记录)
- 编译: `build.bat` BUILD OK(Release, 我改动零新增警告)。compat 单测 **241 passed / 0 failed**(不回归)。
- rpc 实测(debug-server 8629, `temp/s2b_verify.py`, 自造 5 图):
  · `s2b_text.svg` → curves=1 + 文本层 **8 项**(bold/italic/渐变/middle/end/多行 tspan/entity+fill-opacity),
    烘焙墨迹 5026px, 未编辑导出**逐字节一致**。
  · `s2b_use.svg` → use+symbol(xlink:href/href、viewBox 缩放、嵌套 g transform、opacity)展开 **8 条曲线**,
    symbol 内 text →文本层墨迹 114px, 未编辑导出逐字节一致; 脏化导出 `<use>=0 / <path>=8 / <text>=1`(降级副本)。
  · `s2b_image.svg` → data URI(base64)×2 + 相对路径 png×1 → **3 个像素层**(尺寸/offset/opacity 对等),
    未编辑导出逐字节一致; mixed 的 `xMidYMid slice` 覆盖裁剪落位正确(540×540@30,-60)。
  · `s2b_clip.svg` → userSpaceOnUse 与 objectBoundingBox clipPath → **2 个 curve-mask 层**(`裁剪:<id>`),
    mask/filter 引用元素剥离不误渲染, 未编辑导出逐字节一致。
  · `s2b_mixed.svg` → curves=9(含 symbol 副本)+clip 共享蒙版层×1+image×2+文本层(6 项), 未编辑导出逐字节一致;
    脏化导出 `<use>=0 <text>=6 <tspan>=6 <image>=2(data:image URI) clip-path=0 <path>=16`。
- 本事务修复的既有缺陷: svgPreScanShapes 不进容器+无深度匹配致序错位(#3037)、`.fcc` 曲线蒙版层往返丢
  `isMaskLayer`(载入/片段合并/导入三路径)、use→symbol 目标被 `svgIsNoRenderTag` 误挡致展开失效、
  parsePaint alpha 误读 parseColor 高位致文本项全丢弃、clipRefs 逐曲线重复建层。
- 遗留(待 Phase C): pattern/mask/filter **显示**求值(离屏/混合/滤镜)、看图侧 text 通道、
  text-anchor middle/end 显示居中近似、逐曲线 maskLinks 精确绑定、use 引用 image、
  `em/ex` 长度单位、CSS 类与继承(display:inline-block 等)未参与可见性判定。
