// ============================================================================
// glsl/common/water_mask.glsl — 水面线框mask采样公共库 (#1797 shader去重)
// 同源: cs_physics(maskLocal19+waterMaskAt) / cs_emit(waterMaskAt内联版) 统一。
// ⚠ 使用者必须在 #include 之前声明以下 uniform (GLSL禁止重复声明):
//    uniform float uWaterMaskActive;
//    uniform vec2  uWaterMaskCosSin;
//    uniform vec4  uFishMaskRect;      // (cx,cy,hw,hh) 鱼域坐标, y上
//    uniform sampler2D uWaterMaskTex;
//    uniform sampler2D uWaterFieldTex; // #1955 v17: 最近水点场(TEXTURE8)
//    uniform vec2  uWaterFieldInfo;    // (场分辨率, 有水1/无水0)
//    (后者由CPU bindWaterMaskUniforms绑定, 无水/无场时绑0+info=0, 须waterFieldOk门控)
// #1778R19: 鱼域pos → mask局部坐标(矩形心原点, 已旋转) — 唯一坐标出口。
// ⚠ y必须取反: 鱼域y上, mask纹理v=0=图顶(y向下) — 旧代码 fy=H/2−pos.y 的
// 取反语义必须保留(d.y=rect.y−pos.y), 漏取反=v镜像=鱼全出生在镜像水域
// (实测w.jpg: 鱼全上楼区=风主#8383"出生/活动脱离水面mask"回归根因)。
// 旋转绕矩形心, 平移不变 → 鱼域与mask局部共用cosSin。
vec2 maskLocal19(vec2 posPx, out vec2 rHalf19){
    vec2 d19 = vec2(posPx.x - uFishMaskRect.x, uFishMaskRect.y - posPx.y);
    rHalf19 = uFishMaskRect.zw;
    return vec2(uWaterMaskCosSin.x*d19.x + uWaterMaskCosSin.y*d19.y,
                -uWaterMaskCosSin.y*d19.x + uWaterMaskCosSin.x*d19.y);
}
// 水面mask采样: 鱼域px → mask UV; 无mask=1全域放行(风主: 不在线框内不用mask)
// #1699R6h9f: v=l.y/hh直通(l.y已y向下, mask row0=曲线v=0=图片顶)
float waterMaskAt(vec2 posPx){
    if(uWaterMaskActive < 0.5) return 1.0;
    vec2 rH19;
    vec2 l19 = maskLocal19(posPx, rH19);
    vec2 muv = vec2(l19.x/max(2.0*rH19.x, 1.0)+0.5,
                    l19.y/max(2.0*rH19.y, 1.0)+0.5);
    if(muv.x < 0.0 || muv.x > 1.0 || muv.y < 0.0 || muv.y > 1.0) return 0.0;
    return textureLod(uWaterMaskTex, muv, 0.0).r;
}
// ── #1955 v17: 最近水点场查询 ──
// CPU在setWaterMask像素变更时多源BFS预计算(见rebuildWaterFieldLocked_):
// 每cell存"该cell的最近水点"uv(xy=raw>127任意水 / zw=raw≥217深水, 无深水=xy)。
// 查询=采样点所在mask cell一次texelFetch → 水点uv → maskLocal19逆变换回鱼域px。
// 返回点=水cell中心 → waterAt3(返回点)≥0.5数学保证(texel中心双线性=原值)。
// 场存uv与显示缩放/平移/旋转解耦(变换在查询时做) → 任意图尺寸/缩放零硬编码。
// 消费: 域心水内化/锚点回水/目标钳制/软推找水/出生水域采样(#1955全链)。
bool waterFieldOk(){
    return uWaterFieldInfo.x >= 1.0 && uWaterFieldInfo.y > 0.5;
}
vec2 waterFieldAt(vec2 posPx, bool deepF){
    vec2 rF;
    vec2 lF = maskLocal19(posPx, rF);
    float resF = uWaterFieldInfo.x;
    vec2 muvF = vec2(lF.x/max(2.0*rF.x, 1e-4)+0.5,
                     lF.y/max(2.0*rF.y, 1e-4)+0.5);
    vec2 cuvF = clamp(muvF, vec2(0.0), vec2(1.0));   // 图外=贴边cell(水At3同语义)
    ivec2 cellF = ivec2(min(cuvF * resF, vec2(resF - 1.0)));
    vec4 fldF = texelFetch(uWaterFieldTex, cellF, 0);
    vec2 lcF = ((deepF ? fldF.zw : fldF.xy) - 0.5) * 2.0 * rF;
    // uv→局部→鱼域px (maskLocal19逆: pos=cx+(c·lx−s·ly, cy−(s·lx+c·ly)))
    return vec2(uFishMaskRect.x + uWaterMaskCosSin.x*lcF.x
                                 - uWaterMaskCosSin.y*lcF.y,
                uFishMaskRect.y - uWaterMaskCosSin.y*lcF.x
                                 - uWaterMaskCosSin.x*lcF.y);
}
