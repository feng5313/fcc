// (#2744) 蒙版图层画布表示: 棋盘格 × 蒙版alpha × 整体不透明度(0.2)
// 蒙版图层语义 = 编辑范围限制器(不参与像素合成/不擦除下方图层), 自身无可见
// 像素 → 画布上用高透明度棋盘格显示其覆盖范围(蒙版不透明区), 让用户直观
// 看到蒙版作用范围。
// 棋盘格在"画布空间"推算: 调用方传入 图层uv→画布uv 的仿射, 因此无论蒙版层
// 尺寸/偏移/旋转/缩放如何, 格尺寸与相位都与画布透明区背景棋盘
// (ps.hlsl 的 uCheckerMode 分支: floor(canvasUv*checkerScale) 取奇偶,
//  102/255 与 153/255 双色)完全一致 — 蒙版棋盘跨层边界也能与背景棋盘对齐。
// 输出预乘alpha(与编辑器图层合成RT的blend约定一致: src*1 + dst*(1-srcA))。
Texture2D uMaskTex : register(t0);
SamplerState uSamp : register(s0);
cbuffer MaskCheckerConst : register(b0) {
    float4 uAff0;   // xyz = 画布U = x*uv.x + y*uv.y + z (w未用)
    float4 uAff1;   // xyz = 画布V = x*uv.x + y*uv.y + z (w未用)
    float4 uPar;    // x,y = 棋盘密度(画布uv乘该值取整, =画布宽/8 与 画布高/8)
                    // z = 整体不透明度(需求=0.2)  w = HDR线性输出(1=pow2.2)
    float4 uPar2;   // x = 蒙版采样通道: 0=取.r(单通道RT) 1=取.a(RGBA蒙版纹理)
};
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    // ① 画布空间棋盘格(与画布背景棋盘同图案/同相位/同格尺寸)
    float2 cuv = float2(uAff0.x * i.uv.x + uAff0.y * i.uv.y + uAff0.z,
                        uAff1.x * i.uv.x + uAff1.y * i.uv.y + uAff1.z);
    float2 cc = floor(cuv * uPar.xy);
    float checker = fmod(cc.x + cc.y, 2.0);
    float g = lerp(102.0 / 255.0, 153.0 / 255.0, checker);
    if (uPar.w > 0.5) g = pow(g, 2.2);   // 同ps.hlsl: HDR线性输出域同样解码
    // ② 蒙版不透明区调制(蒙版纹理 = 覆盖范围强度)
    float4 m = uMaskTex.Sample(uSamp, i.uv);
    float mask = (uPar2.x > 0.5) ? m.a : m.r;
    float a = saturate(mask) * uPar.z;
    return float4(g * a, g * a, g * a, a);
}
