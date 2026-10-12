// ============================================================================
// hlsl/common/water_mask.hlsl — 水面线框mask采样公共库 (DX11译自 glsl/common/water_mask.glsl)
// 同源: cs_physics(maskLocal19+waterMaskAt) / cs_emit(waterMaskAt内联版) 统一。
// ⚠ 使用者必须在 #include 之前可见以下资源 (HLSL全局对象, 禁止重复声明):
//    cbuffer b1成员: float uWaterMaskActive; float2 uWaterMaskCosSin;
//                    float4 uFishMaskRect;   // (cx,cy,hw,hh) 鱼域坐标, y上
//    Texture2D uWaterMaskTex  (t39, 配 s0=linear+clamp 采样)
//    Texture2D uWaterFieldTex (t41, 最近水点场(TEXTURE8), Load直取)
//    float2 uWaterFieldInfo;  // (场分辨率, 有水1/无水0)
//    (后者由CPU bindWaterMaskUniforms绑定, 无水/无场时绑0+info=0, 须waterFieldOk门控)
// 屏幕px → mask局部坐标(矩形心原点, 已旋转) — 唯一坐标出口。
// ⚠ 输入=判定域屏幕px(鱼位置须先fishScrXY视投影, 见上); 直传平面pos.xy
// 在视角Δ≠0时错位(渲染Rx旋转泄漏z到屏幕y)。
// ⚠ y必须取反: 屏幕y上, mask纹理v=0=图顶(y向下), 即 d.y=rect.y−pos.y;
// 漏取反=v镜像=鱼全出生在镜像水域。
// 旋转绕矩形心, 平移不变 → 屏幕系与mask局部共用cosSin。
float2 maskLocal19(float2 posPx, out float2 rHalf19){
    float2 d19 = float2(posPx.x - uFishMaskRect.x, uFishMaskRect.y - posPx.y);
    rHalf19 = uFishMaskRect.zw;
    return float2(uWaterMaskCosSin.x*d19.x + uWaterMaskCosSin.y*d19.y,
                  -uWaterMaskCosSin.y*d19.x + uWaterMaskCosSin.x*d19.y);
}
// 水面mask采样: 屏幕px → mask UV; 无mask=1全域放行(不在线框内不用mask)
// v=l.y/hh直通(l.y已y向下, mask row0=曲线v=0=图片顶)
float waterMaskAt(float2 posPx){
    if(uWaterMaskActive < 0.5) return 1.0;
    float2 rH19;
    float2 l19 = maskLocal19(posPx, rH19);
    float2 muv = float2(l19.x/max(2.0*rH19.x, 1.0)+0.5,
                        l19.y/max(2.0*rH19.y, 1.0)+0.5);
    if(muv.x < 0.0 || muv.x > 1.0 || muv.y < 0.0 || muv.y > 1.0) return 0.0;
    return uWaterMaskTex.SampleLevel(s0, muv, 0.0).r;   // GL: textureLod → s0=linear+clamp
}
// ── 鱼判定视投影(vs_particle_mesh L349同源Rx(camEffAng)) ──
// 渲染把鱼位置绕X轴旋转Δ=camPitch−锚90°: 屏幕y=y·ce−z·se。
// mask纹理域=屏幕图片域 → 判定必须用视投影屏幕px(平面pos.xy直采样
// 在Δ≠0时z泄漏屏幕y±0.59·|z|=鱼视觉出框而判定仍水内)。
// Δ=0(俯视锚/特写)ce=1,se=0恒等。
// ce/se由消费方按emitter视角修正链计算(water鱼未动滑条0.5→0/特写→0.5)。
float2 fishScrXY(float3 p, float ce, float se){
    return float2(p.x, p.y * ce - p.z * se);
}
// 屏幕点→平面点(保持z): y=(sy+z·se)/ce — ce侧视(→0)钳0.15防病态
float fishPlaneY(float sy, float z, float ce, float se){
    float c = (abs(ce) < 0.15) ? (ce >= 0.0 ? 0.15 : -0.15) : ce;
    return (sy + z * se) / c;
}
// 屏幕向量→平面3D方向(Rx(−Δ)逆映射, b3先例): (v.x, v.y·ce, −v.y·se)
float3 fishScrDir3(float2 v, float ce, float se){
    return float3(v.x, v.y * ce, -v.y * se);
}
// 最近水点场查询 ──
// CPU在setWaterMask像素变更时多源BFS预计算(见rebuildWaterFieldLocked_):
// 每cell存"该cell的最近水点"uv(xy=raw>127任意水 / zw=raw≥217深水, 无深水=xy)。
// 查询=采样点所在mask cell一次texelFetch(Load) → 水点uv → maskLocal19逆变换回屏幕px。
// 返回点=水cell中心 → waterAt3(返回点)≥0.5数学保证(texel中心双线性=原值)。
// 场存uv与显示缩放/平移/旋转解耦(变换在查询时做) → 任意图尺寸/缩放零硬编码。
// 消费: 域心水内化/锚点回水/目标钳制/软推找水/出生水域采样(全链)。
// ⚠ 返回值=屏幕px(判定域); 行为目标需fishPlaneY/fishScrDir3逆映射回平面系。
bool waterFieldOk(){
    return uWaterFieldInfo.x >= 1.0 && uWaterFieldInfo.y > 0.5;
}
float2 waterFieldAt(float2 posPx, bool deepF){
    float2 rF;
    float2 lF = maskLocal19(posPx, rF);
    float resF = uWaterFieldInfo.x;
    float2 muvF = float2(lF.x/max(2.0*rF.x, 1e-4)+0.5,
                         lF.y/max(2.0*rF.y, 1e-4)+0.5);
    float2 cuvF = clamp(muvF, float2(0.0, 0.0), float2(1.0, 1.0));   // 图外=贴边cell(水At3同语义)
    int2 cellF = int2(min(cuvF * resF, float2(resF - 1.0, resF - 1.0)));
    float4 fldF = uWaterFieldTex.Load(int3(cellF, 0));   // GL: texelFetch → Load
    float2 lcF = ((deepF ? fldF.zw : fldF.xy) - 0.5) * 2.0 * rF;
    // uv→局部→鱼域px (maskLocal19逆: pos=cx+(c·lx−s·ly, cy−(s·lx+c·ly)))
    return float2(uFishMaskRect.x + uWaterMaskCosSin.x*lcF.x
                                     - uWaterMaskCosSin.y*lcF.y,
                  uFishMaskRect.y - uWaterMaskCosSin.y*lcF.x
                                     - uWaterMaskCosSin.x*lcF.y);
}
