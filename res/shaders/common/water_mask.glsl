// ============================================================================
// common/water_mask.glsl — 水面线框mask采样公共库 (#1797 shader去重)
// 同源: cs_physics(maskLocal19+waterMaskAt) / cs_emit(waterMaskAt内联版) 统一。
// ⚠ 使用者必须在 #include 之前声明以下 uniform (GLSL禁止重复声明):
//    uniform float uWaterMaskActive;
//    uniform vec2  uWaterMaskCosSin;
//    uniform vec4  uFishMaskRect;      // (cx,cy,hw,hh) 鱼域坐标, y上
//    uniform sampler2D uWaterMaskTex;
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
