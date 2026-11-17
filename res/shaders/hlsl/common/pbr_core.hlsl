// ============================================================================
// pbr_core.hlsl — 通用渲染架构共享 PBR 着色核心 (DX11译自 glsl/common/pbr_core.glsl)
//
// 粒子系统 (fs_particle_mesh.hlsl) 与 FBX 场景查看器 (scene/fs_scene_mesh.hlsl)
// 统一使用本文件的 BRDF 数学核心 — 单一事实源, 两大管线观感严格一致。
//
// 包含 (与 fbx CPU 光栅 pbrShadeFbx 逐项同构):
//   ggxNDF    — GGX/Trowbridge-Reitz 法线分布 (窄叶锐利高光峰)
//   smithVis  — height-correlated Smith 联合遮蔽-阴影 (Karis 2013)
//   schlickF  — Schlick 菲涅尔近似
//   rgb2hsv / hsv2rgb — 各向异性结构色 HSV 色相偏移空间转换
// #2566追加(全门控, 关闭=逐位零回归):
//   envBRDFApprox — Karis环境BRDF解析近似(split-sum LUT免纹理版)
//   pbrShadowFactor — 方向光阴影图PCF 5-tap采样
//   pbrShadeCore扩展 — ctx.shadowMul×方向项(环境光不吃阴影);
//   ctx.iblCtl开启时: 天空cubemap环境镜面(按roughness选mip)+辐照度漫反射
//   (粗端mip), 环境光按比例让位防双重计入。
// ============================================================================
#ifndef PBR_CORE_HLSL
#define PBR_CORE_HLSL

// #2566 模型IBL/阴影全局资源 (未绑定=未采样时D3D11返回0, 安全)
TextureCube     uEnvRad   : register(t45);  // 天空辐射cubemap (model_ibl bake)
Texture2D<float> uShadowMap : register(t46); // 1024²方向光深度图 (R32F读)

// IBL mip映射常量 (cubemap 128²=8级mip; 消费方与bake模块model_ibl同步)
#define PBR_IBL_SPEC_LOD_MAX 6.0   // 镜面: lod = roughness×6 (0=全反射..6=全糊)
#define PBR_IBL_DIFF_LOD     5.0   // 辐照度: 粗端mip≈上半球平均

// Karis解析环境BRDF近似 (split-sum的LUT免纹理版, Lagarde'14/mobile标准)
float3 envBRDFApprox(float3 F0, float rough, float NoV){
    const float4 c0 = float4(-1.0, -0.0275, -0.572, 0.022);
    const float4 c1 = float4( 1.0,  0.0425,  1.04, -0.04);
    float4 r = rough * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
    float2 ab = float2(-1.04, 1.04) * a004 + r.zw;
    return F0 * ab.x + ab.y;
}

// 方向光阴影PCF 5-tap (中心+四角对角): luvz=光空间裁剪坐标(ortho w=1)
// NoL用于斜率偏置; strength=阴影浓度(0=无阴影1=全暗); texel=1/图尺寸。
// 箱外/背面恒1.0(照亮)。
float pbrShadowFactor(float3 luvz, float NoL, float strength, float2 texel,
                      SamplerState smp){
    float2 uv = luvz.xy * 0.5 + 0.5;
    if (uv.x < 0.002 || uv.x > 0.998 || uv.y < 0.002 || uv.y > 0.998 ||
        luvz.z <= 0.0 || luvz.z > 1.0) return 1.0;
    float bias = 0.0012 + 0.0028 * (1.0 - saturate(NoL));
    float d = luvz.z - bias;
    float lit = 0.0;
    lit += (uShadowMap.SampleLevel(smp, uv, 0).r < d) ? 0.0 : 1.0;
    lit += (uShadowMap.SampleLevel(smp, uv + texel * float2( 1.0,  1.0), 0).r < d) ? 0.0 : 1.0;
    lit += (uShadowMap.SampleLevel(smp, uv + texel * float2(-1.0,  1.0), 0).r < d) ? 0.0 : 1.0;
    lit += (uShadowMap.SampleLevel(smp, uv + texel * float2( 1.0, -1.0), 0).r < d) ? 0.0 : 1.0;
    lit += (uShadowMap.SampleLevel(smp, uv + texel * float2(-1.0, -1.0), 0).r < d) ? 0.0 : 1.0;
    return lerp(1.0, lit * 0.2, saturate(strength));
}

// GLSL mod为floor语义(HLSL fmod是截断语义, 负数结果不同) — 按规范 a-b*floor(a/b)
float pbrMod(float a, float b){ return a - b * floor(a / b); }

// GGX法线分布函数 D(NdotH, α) — Trowbridge-Reitz分布
// 微表面理论: D描述法线指向H方向的微面密度; N接近H的像素产生可见高光斑
// a²/π / (NdotH²×(a²-1)+1)²  (省略π由Vis的0.5系数补偿)
float ggxNDF(float NdotH, float a){
    float a2=a*a;                            // a²=roughness⁴: GGX的alpha平方参数
    float f=(NdotH*a2-NdotH)*NdotH+1.0;      // 分母核心
    return a2/max(f*f, 1e-8);                // max防爆零
}

// Smith联合遮蔽-阴影函数 Vis(NdotV, NdotL, a²) — height-correlated (Karis 2013)
// 模拟微表面掠射角互相遮挡; G/(4×NdotV×NdotL)合并为0.5/(gv+gl)
float smithVis(float NdotV, float NdotL, float a2){
    float gv=NdotL*sqrt(NdotV*NdotV*(1.0-a2)+a2);
    float gl=NdotV*sqrt(NdotL*NdotL*(1.0-a2)+a2);
    return 0.5/max(gv+gl, 1e-8);
}

// Schlick菲涅尔近似 F(V·H, F0) — 掠射角反射率趋近100%
float3 schlickF(float VH, float3 F0){
    return F0+(1.0-F0)*pow(1.0-VH, 5.0);
}

// RGB→HSV (6段线性模型; 黑色保护: 无色相)
float3 rgb2hsv(float3 c){
    float cmax = max(c.r, max(c.g, c.b));
    float cmin = min(c.r, min(c.g, c.b));
    float delta = cmax - cmin;
    if(cmax < 1e-6) return float3(0.0, 0.0, 0.0);
    float h = 0.0;
    if(delta > 1e-6){
        if(cmax == c.r){
            h = 60.0 * pbrMod((c.g - c.b) / delta, 6.0);
        } else if(cmax == c.g){
            h = 60.0 * ((c.b - c.r) / delta + 2.0);
        } else {
            h = 60.0 * ((c.r - c.g) / delta + 4.0);
        }
        h = h / 360.0;
    }
    float s = (cmax > 1e-6) ? delta / cmax : 0.0;
    return float3(h, s, cmax);
}

// HSV→RGB
float3 hsv2rgb(float3 hsv){
    float h = hsv.x * 360.0;
    float s = hsv.y, v = hsv.z;
    float c = v * s;
    float x = c * (1.0 - abs(pbrMod(h / 60.0, 2.0) - 1.0));
    float m = v - c;
    float3 rgb;
    if(h < 60.0)       rgb = float3(c, x, 0.0);
    else if(h < 120.0) rgb = float3(x, c, 0.0);
    else if(h < 180.0) rgb = float3(0.0, c, x);
    else if(h < 240.0) rgb = float3(0.0, x, c);
    else if(h < 300.0) rgb = float3(x, 0.0, c);
    else               rgb = float3(c, 0.0, x);
    return rgb + m;
}

// ============================================================================
// pbrShadeCore — 通用 PBR 着色核心 (粒子/场景统一)
// 与 pbrShadeMesh 同构: wrap双面漫反射 + 环境光黑图兜底0.30 + GGX双叶高光
// + 能量守恒kd + 各向异性HSV结构色掠射角色相偏移。调用方按各自管线
// (粒子=视图空间V=(0,0,1) + perlin贴图法线 / 场景=世界空间camDirV + 解析
// 噪声法线) 提供输入 — BRDF数学100%共享。
// ============================================================================
struct PbrCoreCtx {
    float3 N;              // 几何法线(已双面翻转, 单位)
    float3 V;              // 视线方向(指向相机, 单位)
    float3 L;              // 光源方向(指向光源, 单位)
    float lStr;          // 光照强度 0~2
    float3 envAmbient;     // 全局环境光颜色(图片平均色)
    float ambCoef;       // 环境光系数 0~2
    float4 aniso;          // 各向异性 xyz=颜色 w=强度(0=关)
    float useNormalMap;  // 0/1
    float normalStrength;// 法线贴图强度
    float roughness;     // 粗糙度
    float metallic;      // 金属度
    float specScale;     // 高光强度
    // ---- #2566 IBL/阴影 (默认值=关闭; 调用方零初始化ctx后逐字段赋值) ----
    float shadowMul;     // 方向光阴影因子(1=照亮=与旧版逐位一致; <1衰减方向项)
    float4 iblCtl;       // x=IBL启用(>0.5) y=强度 z=视空间→天空世界系翻Z(粒子域=1) w=-
};

// 返回: 漫反射+高光+各向异性结构色+IBL环境项 (最终色)
// NspecOverride: 法线贴图扰动后的高光法线(未扰动传 x<-10 哨兵 → 用几何法线)
// smp: 采样器(IBL/阴影图采样; 两大管线各自s0)
float3 pbrShadeCore(float3 baseColor, float3 NspecOverride, PbrCoreCtx C,
                    SamplerState smp){
    // 环境光: 强度由lStr推导 + 黑图兜底0.30 + ambCoef乘法总开关
    // #2736风主令: lStr>1增强段超线性 — 满档(2.0)全模型亮到发白;
    // lStr≤1段逐位不变(零回归)
    float e = max(C.lStr - 1.0, 0.0);            // >1增强量 0..1
    float ambientStrength = lerp(0.08, 0.30, clamp(C.lStr, 0.0, 1.0))
                          + e * (0.30 + 1.60 * e);   // 1→0.30, 1.5→0.70, 2→1.90
    float ambCoef = max(C.ambCoef, 0.0);
    float3 envA = max(C.envAmbient, float3(0.30, 0.31, 0.33));
    float3 ambientColor = envA * (ambientStrength + min(ambCoef, 1.0)) * clamp(ambCoef, 0.0, 1.0)
                        + float3(max(ambCoef - 1.0, 0.0), max(ambCoef - 1.0, 0.0), max(ambCoef - 1.0, 0.0)); // GL: vec3(scalar) splat → float3(x,x,x)
    // #2736: >1段环照白光补偿 — envA乘子对侧/背光面封顶过低, 补无方向白光
    // 使满档时全部表面过曝(1.5→+0.63, 2.0→+2.10)
    ambientColor += float3(0.85, 0.87, 0.90) * (0.50 * e + 1.50 * e * e);
    // #2566 IBL协调: 环境让位预算+天空供给回退 (防双重计入且亮度守恒):
    // budget=22.5%环境光亮度; 供给=天空辐照度漫反射亮度; fb=sat(supply/budget)。
    // 天空亮→全额让位(预算由天空接管); 天空暗/IBL弱→按比例少让位(假环境保底,
    // 即"回退纯色环境"语义); 净亮度变化=supply-budget*fb>=0, IBL开启永不暗化。
    float3 iblDiff = float3(0, 0, 0);
    if (C.iblCtl.x > 0.5) {
        float3 Nw = C.N;
        if (C.iblCtl.z > 0.5) Nw = float3(Nw.x, Nw.y, -Nw.z);
        iblDiff = uEnvRad.SampleLevel(smp, Nw, PBR_IBL_DIFF_LOD).rgb
                * baseColor * (1.0 - C.metallic) * C.iblCtl.y * 0.30;
        const float3 LUM = float3(0.2126, 0.7152, 0.0722);
        float budget = 0.225 * dot(ambientColor, LUM);
        float supply = dot(iblDiff, LUM);
        float fb = budget > 1e-4 ? saturate(supply / budget) : 0.0;
        ambientColor *= 1.0 - 0.225 * fb;
    }
    // #2566 阴影因子只衰减方向光(漫反射方向项+双叶高光), 环境光/IBL不受阴影;
    // shadowMul=1.0时dirStr≡C.lStr(IEEE x*1.0==x, 逐位零回归)
    float dirStr = C.lStr * C.shadowMul;

    float3 N = C.N;                 // 几何法线(平滑, 漫反射/各向异性用)
    float3 geoN = N;
    // 法线贴图扰动: 仅高光; NspecOverride非负长度=调用方已提供扰动法线
    float3 N_spec = N;
    if(NspecOverride.x > -10.0) N_spec = normalize(NspecOverride);

    float3 L = C.L;
    float3 V = C.V;
    float3 H = normalize(L + V);

    // 有符号NdotV: 正反面 — 阶跃0.35→渐变0.55 (体侧生硬明暗分界线根治)
    float facingDot = dot(N, V);
    float facingMul = (facingDot >= 0.0) ? 1.0 : lerp(1.0, 0.55, clamp(-facingDot*2.5, 0.0, 1.0));

    // wrap双面漫反射
    float NdotL = max(abs(dot(N, L)) * 0.5 + 0.5 * max(dot(N, L), 0.0), 0.0);
    float NdotV = max(abs(dot(N, V)), 0.001);
    float NdotH = max(dot(N_spec, H), 0.0);
    float VdotH = max(dot(V, H), 0.001);

    // GGX双叶高光 (窄叶roughness锐利细节 + 宽叶0.75宽角度柔和可见性)
    float metallic = C.metallic;
    float3 F0 = lerp(float3(0.04, 0.04, 0.04), baseColor, metallic);

    float a = C.roughness * C.roughness;
    float a2 = a * a;
    float specNdotL = max(abs(dot(N_spec, L)) * 0.5 + 0.5 * max(dot(N_spec, L), 0.0), 0.0);
    float specNdotV = max(abs(dot(N_spec, V)), 0.001);

    float D = ggxNDF(NdotH, a);
    float Vis = smithVis(specNdotV, specNdotL, a2);
    float3 F = schlickF(VdotH, F0);
    float lGate = clamp(dirStr, 0.0, 1.0);   // #2566: 阴影衰减(=1.0时与C.lStr逐位一致)
    float3 specular = D * Vis * F * specNdotL * C.specScale * 3.0 * lGate;

    float roughWide = 0.75;
    float aWide = roughWide * roughWide;
    float a2Wide = aWide * aWide;
    float D_wide = ggxNDF(NdotH, aWide);
    float Vis_wide = smithVis(specNdotV, specNdotL, a2Wide);
    specular += D_wide * Vis_wide * F * specNdotL * C.specScale * 1.0 * lGate;

    // 漫反射 (能量守恒 kd; 环境光不吃kd/facingMul)
    // #2736风主令: 方向项增益 lStr≤1恒0.70(逐位零回归); >1超线性
    // (1.5→×2.08, 2.0→×4.60) — 满档全模型漫反射过曝发白
    float3 kd = (1.0 - F) * (1.0 - metallic);
    float dirBoost = 1.0 + 0.70 * e + 2.90 * e * e;
    float3 diffuse = baseColor * (ambientColor + facingMul * kd * NdotL * dirStr * 0.70 * dirBoost);

    // 各向异性结构色: 特定角度(掠射带)下向设定颜色偏色 — 亮度保持式偏色:
    // aniso色按当前diffuse亮度缩放后lerp, 只偏色相/饱和度, 明度结构不变
    // (不用HSV色相旋转 — 最短路径可达±180°跨色族, 会产生彩虹分层带与明度台阶)。
    // 强度全量程0..2直乘 + anisoFactor^0.7γ提升: 正对相机时anisoFactor仅
    // 0.1~0.2, γ展开后 w=0.5细微/1明显/2角度带中心饱和全偏, 响应单调无阈值。
    float3 finalDiffuse = diffuse;
    if(C.aniso.w > 0.001){
        float signedNdotV = dot(geoN, V);
        float geoNdotL = dot(geoN, L);
        float anisoFactor = 1.0 - geoNdotL * geoNdotL;
        anisoFactor *= 0.4 + 0.6 * (1.0 - abs(signedNdotV));
        if(anisoFactor > 0.001){
            float lumD = max(dot(diffuse, float3(0.333, 0.333, 0.333)), 1e-4);
            float lumA = max(dot(C.aniso.xyz, float3(0.333, 0.333, 0.333)), 1e-4);
            float3 target = C.aniso.xyz * (lumD / lumA);
            float blend = min(pow(anisoFactor, 0.7) * clamp(C.aniso.w, 0.0, 2.0), 1.0);
            finalDiffuse = lerp(diffuse, target, blend);
        }
    }

    float3 colOut = finalDiffuse + specular;
    // ---- #2566 IBL: 天空环境镜面 + 辐照度漫反射 (iblCtl.x>0.5; 关闭=零执行零回归) ----
    // cubemap=天空世界系(+Y上+Z前); 粒子域视空间(+Z朝相机)由iblCtl.z翻Z对齐,
    // 场景域(fs_scene_mesh)世界空间恒等。
    if (C.iblCtl.x > 0.5) {
        float3 Nw = C.N;
        float3 Vw = C.V;
        if (C.iblCtl.z > 0.5) {
            Nw = float3(Nw.x, Nw.y, -Nw.z);
            Vw = float3(Vw.x, Vw.y, -Vw.z);
        }
        float3 R = reflect(-Vw, Nw);
        // 环境镜面: mip链按roughness选mip × Karis DFG近似(能量守恒F0/kd同源);
        // 天空漫反射iblDiff在上方按让位预算算好, 此处全额加入(亮度守恒)
        float3 specRad = uEnvRad.SampleLevel(smp, R, C.roughness * PBR_IBL_SPEC_LOD_MAX).rgb;
        float3 fS = envBRDFApprox(F0, C.roughness, NdotV);
        colOut += specRad * fS * C.iblCtl.y * 0.55;
        colOut += iblDiff;
    }
    return colOut;
}

#endif // PBR_CORE_HLSL
