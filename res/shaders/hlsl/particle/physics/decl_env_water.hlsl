// ============================================================================
// [cs_physics·decl_env_water.hlsl] 碰撞纹理/水域mask(最近水点场)/生物网格 声明 + common库展开
// (DX11译自 glsl/particle/physics/decl_env_water.glsl; 松散uniform已并入decl_core.hlsl的b1,
//  此处仅纹理/采样器资源声明+函数; 纹理寄存器按规范2A: t36 collision, t39 waterMask,
//  t41 waterField, t37 rippleHFPhy)
// 管线位置: 翻译单元声明区
// ============================================================================
Texture2D uCollisionTex : register(t36);   // GL TEXTURE4像素碰撞(规范2A: t(32+4))
SamplerState s0 : register(s0);   // linear + clamp (waterMask等采样)
SamplerState s1 : register(s1);   // point + clamp
// 水面线框mask (鱼群活动域限制; 出生rejection在cs_emit同源实现)
// — CPU bindWaterMaskUniforms每帧写入 (GL TEXTURE7 → t39)
Texture2D uWaterMaskTex : register(t39);
// 最近水点场(GL TEXTURE8, CPU setWaterMask像素变更时BFS预计算) —
// 每mask cell存最近水点uv(xy=任意水/zw=深水), 查询=一次texelFetch(Load)精确取水点。
// 避免径向步进漏检窄水带与步长/步数硬编码随图缩放失效,
// 水域钳制全链(域心/锚点/目标/软推)单源切换。
Texture2D uWaterFieldTex : register(t41);  // RGBA32F res×res (规范2A: t41)
// #9888 GL水波sim高度场(GL TEXTURE9; R=height; 域=全FBO[0,1]² v向上) → t37
Texture2D uRippleHFPhy : register(t37);
// #10284 波面信息图(dx11ocean surfaceInfoSrv; RGBA16F 图片UV域) → t40:
//   R=叠加波面高度m(grid面+FFT主/细节+交互波, 岸坡截断) G,B=浮力方向(法线)
//   xz A=水流速度m/s(A<0=非水面无效)。流向单位向量=全局水流方向
//   (uOceanAlignD.w>0.5 模式: D.xy)。浮叶贴波面起伏/随流漂移消费。
Texture2D uOceanSurfTex : register(t40);
// #2990 变体浮力船体包围盒 (t23; float4[type*256+variant]=(rx,yMin,yMax,rz)
// 局部单位域, setMeshData按变体区间展平计算) — 块体浮力按真实几何吃水/排水。
StructuredBuffer<float4> uHullParams : register(t23);
StructuredBuffer<float4> meshVerts : register(t4);
StructuredBuffer<int4> meshInfo : register(t5);
StructuredBuffer<int> meshVarOff : register(t11);
float4 hullOf(uint ty, uint vv) { return uHullParams[ty * 256u + vv]; }
float4 oceanSurfAt(float2 iuv) {
    return uOceanSurfTex.SampleLevel(s0, saturate(iuv), 0.0);
}
// 水面事件: [0]=计数, [4+4i ..]=float4(iuv.xy, 半径m, 波能/(ρgπr²))。
// 不用整块 struct, 避开 D3D11 structured stride 2048B 上限。
static const uint kWaterEvtCap = 256u;
RWStructuredBuffer<uint> waterEvents : register(u6);
void waterEvent(float2 iuv, float radiusM, float ampM) {
    uint ei;
    InterlockedAdd(waterEvents[0], 1u, ei);
    if (ei < kWaterEvtCap) {
        uint b = 4u + ei * 4u;
        waterEvents[b] = asuint(iuv.x);
        waterEvents[b + 1u] = asuint(iuv.y);
        waterEvents[b + 2u] = asuint(radiusM);
        waterEvents[b + 3u] = asuint(ampM);
    }
}
float oceanAnchorV() {
    return (uOceanAlignD.w > 0.5 && uOceanHorizon >= 0.0)
         ? uOceanHorizon : uOceanAlignB.x;
}
// D.w=0 时 D.z 是波峰相速，不是水体流速。
float oceanCurrentSpeed() {
    return uOceanAlignD.w > 0.5 ? max(uOceanAlignD.z, 0.0) : 0.0;
}
float oceanTanHalfFov(float fovV) {
    return tan(max(fovV, 1e-4) * 0.5);
}
float oceanPitchFromV(float v, float anch, float fovV) {
    return atan((anch - v) * 2.0 * oceanTanHalfFov(fovV));
}
float oceanVFromPitch(float pitch, float anch, float fovV) {
    return anch - tan(pitch) / (2.0 * oceanTanHalfFov(fovV));
}
float oceanPxPerM(float pitchC, float dM) {
    float fovV = max(uOceanAlignB.y, 1e-4);
    float c = max(cos(pitchC), 1e-3);
    float pxPerRad = uCollision2.x
                   / max(2.0 * oceanTanHalfFov(fovV) * c * c, 1e-4);
    return pxPerRad / max(c * dM, 1e-3);
}
// 粒子(RT居中px+y上, z深度px) → 3D水面(y=0平面)在当前深度的屏幕投影线。
// 近场可见水面=海洋网格针孔投影; k 与俯仰反变换必须同源。
// 返回(yPx, pitchC, dM): yPx=水线RT居中y上; pitchC=该处射线俯仰(rad<0);
// dM=相机到水面点距离m。
float3 oceanSurfPx(float2 posXY, float zPx) {
    float cPx  = max(uOceanAlignA.w, 1.0);
    float viewZ = max(cPx - zPx, cPx * 0.08);
    float dM   = max(uOceanAlignA.z * viewZ, 1e-3);
    float s    = clamp(-uOceanAlignA.y / dM, -0.9995, 0.9995);
    float pc   = asin(s);
    float slope = s * rsqrt(1.0 - s*s);
    float vC = oceanAnchorV() - slope / (2.0 * oceanTanHalfFov(uOceanAlignB.y));
    return float3((0.5 - vC) * uCollision2.x, pc, dM);
}
float2 oceanHitUV(float2 posScr, float floorYW) {
    return float2(posScr.x, floorYW) * uOceanAlignC.xy + uOceanAlignC.zw;
}
#ifdef WATER_CONTACT_CS
#include "hlsl/particle/common/leaf_curl.hlsl"

int contactVariant(uint ty, uint type, float texIdxF) {
    int tb = uTexBaseAt((int)min(ty, 63u));
    if (tb < 0) return 0;
    if (type == 3u && texIdxF >= uContactDynBase &&
        (uPaperVariantCount <= 0 || texIdxF >= tb + uPaperVariantCount))
        return clamp((int)texIdxF - (uContactDynBase - 10), 10, 15);
    return clamp((int)texIdxF - tb, 0, 255);
}

// xy 为可见最低顶点的 RT 像素坐标，z 为投影比例。
float3 meshWaterContact(uint ty, float texIdxF, int fvidx, float pit, float yaw,
                        float rol, float viewA, uint type, float3 center,
                        float scalePx, float shape, float seed, float seedN, float contactSpeed, float paperSpin) {
    bool leafChain = type <= 3u;
    float camera = 2.0 * max(uWorldScreen.y, uCollision2.x);
    float3 lowest = float3(0.0, 1e9, 1.0);
    int ti = (int)min(ty, 63u);
    int4 info = meshInfo[ti];
    int sv = info.x, nv = info.y;
    if (nv <= 0) return lowest;
    if (info.z < 0) {
        int off = ti * 258 + min(fvidx, -info.z - 1);
        sv += meshVarOff[off];
        nv = meshVarOff[off + 1] - meshVarOff[off];
    } else if (info.z > 0 && (ti == 16 || ti == 5 || ti == 8 || ti == 6)) {
        nv = info.z;
        sv += fvidx * nv;
    }
    float cp = cos(pit), sp = sin(pit);
    float cy = cos(yaw), sy = sin(yaw);
    float cr = info.w >= 2 ? 1.0 : cos(rol);
    float sr = info.w >= 2 ? 0.0 : sin(rol);
    float cv = cos(viewA), svv = sin(viewA);
    bool curledLeaf = type == 0u && builtinLeaf(ty, fvidx);
    LeafCurl curl = (LeafCurl)0;
    if (curledLeaf) curl = sampleLeafCurl(fvidx, seed);
    [loop] for (int vi = 0; vi < nv; vi++) {
        float4 d0 = meshVerts[(sv + vi) * 2];
        float3 mpos = d0.xyz;
        if (leafChain) {
            float4 d1 = meshVerts[(sv + vi) * 2 + 1];
            float2 muv = float2(d0.w, d1.x);
            float3 mnor = d1.yzw;
            if (curledLeaf) {
                float3 tangent;
                mpos = leafSurface(curl, shape, muv, mnor, tangent);
            } else if (type <= 1u) {
                deformLeaf(mpos, mnor, muv, shape, seedN);
            }
            #include "hlsl/particle/type/vs_type2.hlsl"
            float paperFlatW = 1.0;
            float paperTime = uWindParams.z, paperSpeed = contactSpeed;
            #include "hlsl/particle/type/vs_type3.hlsl"
            if(type == 3u && fvidx == 0){
                float fold = newspaperFold(seed, seedN, uWindParams.z, uGlobalWind.xy, contactSpeed);
                mpos.z -= abs(mpos.x) * sin(fold);
                mpos.x *= cos(fold);
            }
        }
        float y1 = mpos.y * cp + mpos.z * sp;
        float z1 = -mpos.y * sp + mpos.z * cp;
        float x2 = mpos.x * cy - z1 * sy;
        float z2 = mpos.x * sy + z1 * cy;
        float y3 = -x2 * sr + y1 * cr;
        float3 rp = float3(x2 * cr + y1 * sr, y3 * cv - z2 * svv, y3 * svv + z2 * cv);
        float3 world = center + rp * scalePx;
        float proj = leafChain ? camera / max(camera - world.z, camera * 0.08) : 1.0;
        if (world.y * proj < lowest.y) lowest = float3(world.xy * proj, proj);
    }
    return lowest;
}
#endif
// 消费端按同一面积还原波能。
float impactAmpM(float massKg, float vMs, float sigmaM) {
    float sig = max(sigmaM, 1e-4);
    float ke = 0.5 * max(massKg, 0.0) * vMs * vMs;
    return ke / (1000.0 * 9.81 * 3.14159265 * sig * sig);
}
float typeMassSlider(uint type, float extraY) {
    uint tIdx = min(type, 16u);
    if (type == 17u) tIdx = 17u;
    float m = uTypeMass[tIdx / 4u][tIdx % 4u];
    if (type >= 18u) {
        int emId = int(extraY);
        m = (emId >= 0 && emId < uEmitterWindCount) ? emitters[emId].windEnv.w : 1.0;
    }
    return m;
}
// 粒子物理尺度: 重力 9.8×100×k → 1m = 100·k px
float particlePxPerM() {
    float k = (uWorldScale.x > 0.0) ? uWorldScale.x
            : (uImgContent.w > 1.0) ? (uImgContent.w / 1000.0)
            : (max(uCollision.w, uCollision2.x) / 1000.0);
    return 100.0 * max(k, 1e-3);
}
float sheetMassPerArea(uint type, int variant, float massSlider) {
    float density = type == 0u ? 0.060 : type == 1u ? 0.036 : type == 2u ? 0.008 : 0.016;
    if (type == 3u) density *= max(varParams[3 * 1024 + variant * 4 + 2].w, 0.05);
    return density * max(abs(massSlider) / (type == 2u ? 0.03 : 1.6), 0.02);
}
// 薄片按展开面积和面密度估算质量；入水动能只取重力轴分量。
void emitSheetImpact(uint type, int variant, float shape, float scalePx,
                     float massSlider, float downPx, float2 iuv) {
    float pxM = particlePxPerM();
    float r = scalePx / pxM;
    float area = 3.14159265 * r * r;
    if (type <= 1u) {
        area *= clamp(shape, 0.1, 1.5);
    } else if (type == 3u) {
        float4 paper = varParams[3 * 1024 + variant * 4];
        if (paper.y > 0.0 && paper.z > 0.0)
            area = 4.0 * r * r * paper.y * paper.z * paper.z;
    }
    float massKg = area * sheetMassPerArea(type, variant, massSlider);
    float v = max(downPx, 0.0) / pxM;
    // 柔性薄片的波能耦合估值 20%，强冲击在 1 mJ 附近平滑限幅。
    float waveJ = 0.20 * 0.5 * massKg * v * v;
    waveJ /= 1.0 + waveJ / 0.001;
    if (waveJ > 0.0)
        waterEvent(iuv, sqrt(area / 3.14159265), waveJ / (1000.0 * 9.81 * area));
}

void emitImpactWave(float2 iuv, float sigmaM, float massKg, float vMs) {
    if (vMs < 0.05 || massKg <= 0.0 || sigmaM <= 0.0) return;
    float amp = impactAmpM(massKg, vMs, sigmaM);
    amp = min(amp, max(2.0 * sigmaM, 0.02));
    if (amp < 1e-7) return;
    waterEvent(iuv, sigmaM, amp);
}
void emitParticleImpact(uint type, uint hv, uint sv, float size, float sizePx,
                        float pxPerM, float massSlider, float vMs, float2 iuv) {
    float sigmaM;
    float massKg;
    float sizeMul = abs(massSlider);
    if (type == 7u) {
        float Dm = 0.001 * clamp(0.6 + 0.20 * size, 0.5, 5.0);
        sigmaM = Dm * 0.5;
        massKg = 1000.0 * 3.14159265 / 6.0 * Dm * Dm * Dm;
        massKg *= max(sizeMul / 10.0, 0.05);
    } else if (type == 8u && hv <= 3u) {
        float Dm = 0.001 * clamp(3.0 + size, 4.0, 15.0);
        sigmaM = Dm * 0.5;
        massKg = 100.0 * 3.14159265 / 6.0 * Dm * Dm * Dm;
        massKg *= max(sizeMul / 0.1, 0.05);
    } else if (type == 8u && hv <= 5u) {
        float Dm = 0.001 * clamp(4.0 + size * 2.0, 5.0, 30.0);
        sigmaM = Dm * 0.5;
        massKg = 917.0 * 3.14159265 / 6.0 * Dm * Dm * Dm;
        massKg *= max(sizeMul / 1.5, 0.05);
        massKg *= 3.0;  // #3902风主令: 冰雹海洋波强度x3 (ke×3→amp×3)
    } else if (type == 14u) {
        float Dm = 0.003;
        sigmaM = Dm;
        massKg = 1000.0 * 3.14159265 / 6.0 * Dm * Dm * Dm;
    } else {
        float rM = max(sizePx * 0.5 / pxPerM, 1e-4);
        sigmaM = rM;
        float rho = 400.0;
        if (type == 4u && sv == 6u) { rho = 2500.0; rM = min(rM, 0.012); sigmaM = rM; }
        else if (type == 4u && sv == 8u) { rho = 3000.0; rM = min(rM, 0.012); sigmaM = rM; }
        else if (type == 4u) { rho = 600.0; rM = min(rM, 0.008); sigmaM = rM; }
        else if (type == 5u) { rho = 600.0; rM = min(rM, 0.18); sigmaM = rM; }
        else if (type == 8u) rho = 3000.0;
        else if (type == 13u) { rho = 900.0; rM = min(rM, 0.015); sigmaM = rM; }
        else if (type == 16u) { rho = 300.0; rM = min(rM, 0.012); sigmaM = rM; }
        else if (type == 17u) { rho = 1.2; }
        massKg = rho * 4.0 / 3.0 * 3.14159265 * rM * rM * rM;
        float defM = 1.0;
        if (type == 8u) defM = (hv <= 3u) ? 0.1 : (hv <= 5u) ? 1.5 : 10.0;
        else if (type == 13u) defM = 5.0;
        massKg *= max(abs(sizeMul) / max(defM, 1e-3), 0.02);
    }
    emitImpactWave(iuv, sigmaM, massKg, vMs);
}
// 水上运动域最小离水高度m (#9888 风主令: 空中实体永远在3D水面以上;
// 与 vs oceanTypeHeight 同值)
float oceanMinHtM(uint t) {
    if (t == 5u)  return 6.0;    // 飞鸟
    if (t == 16u) return 1.5;    // 昆虫
    if (t == 10u) return 2.0;    // 火焰
    if (t == 11u) return 6.0;    // 云雾
    if (t == 12u) return 5.0;    // 烟雾
    return 0.0;
}
// 水面mask采样公共库: maskLocal19/waterMaskAt (与cs_emit同源统一;
// 依赖的uniform已并入b1(decl_core.hlsl): uWaterMaskActive/uWaterMaskCosSin/uFishMaskRect;
// 纹理uWaterMaskTex(t39)/uWaterFieldTex(t41)/采样器s0已在上方声明)
#include "hlsl/common/water_mask.hlsl"

// 生物粒子空间管理系统 — nx×ny×nz格×4槽位网格(GL binding=15→u7, 鱼行为域6专用):
// 满格移动约束 + 槽位增量迁移(claim-then-release) + 邻域行为力数据源(分离/
// 群游/捕食躲避)。uBioGrid.x=0时全部路径旁路(零回归); 域=env bounds轴向均分。
// (uBioGrid/uBioGridMin/uBioGridMax/uBioDim已并入b1(decl_core.hlsl))
#include "hlsl/common/bio_grid.hlsl"
// #2412 真实浮力物理库 (波面状态/波面垂直速度/薄片垂荡/块体排水;
// 消费方=c2_life_ground 叶族漂浮与3D物体浮沉)
#include "hlsl/common/buoyancy.hlsl"
