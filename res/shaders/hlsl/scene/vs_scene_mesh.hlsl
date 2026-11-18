// ============================================================================
// vs_scene_mesh.hlsl — 通用GPU场景渲染 VS (#1876 纯GPU渲染架构, DX11译自
// glsl/scene/vs_scene_mesh.glsl)
//
// 顶点数据全部驻留 StructuredBuffer (统一8float布局=2×float4, 与粒子mesh同构):
//   [xyz,u] [v,nx,ny,nz]
// GPU蒙皮: 每顶点4骨骼索引+权重 (StructuredBuffer), 蒙皮矩阵表逐帧上传
// (bind列主序mat4[]):
//   weighted: p' = Σ w_k · M[bone_k] · p   (与CPU skinMesh逐项同构)
//   非蒙皮mesh: 顶点bidx=该mesh槽位(节点矩阵×geometryToWorld), w=(1,0,0,0)
// 法线: mat3变换后VS内不归一(插值), FS归一 — CPU同语义
//
// ---- 场景域绑定表 (gpu_scene_dx11.cpp 与本文件同步维护) ----
//   t0 = VBuf    StructuredBuffer<float4>  2/顶点
//   t1 = SkinBuf StructuredBuffer<float4>  2/顶点 [bidx][w]
//   t2 = MatTex  Texture2D<float4> (4N×1, RGBA32F) 蒙皮/槽矩阵表 — **#2316骨纹理
//        + #2517对齐粒子链**: 矩阵m第c列=像素(m*4+c, 0)(同行连续4像素=线性
//        寻址, 与vs_particle_mesh loadBone同构), table字节序零重排直传;
//        数据依赖索引的StructuredBuffer访问NVIDIA驱动行为未定义(读错行=
//        蒙皮塌形, Intel宽容), 且本机fxc/D3DCompile旧版拒NonUniformResourceIndex
//        (X3535); #2517实测: 动态索引放y(跨行寻址)且无guard时, anim蒙皮在
//        NVIDIA崩坏/WARP扭曲(同一DXBC两执行器互不兼容) — 现x线性寻址+
//        uMatrixCount guard=粒子链全厂商长期验证模式
//   t3 = SubBuf  StructuredBuffer<int4>    (vertOff,vertCnt,matIdx,-)
//   b0 = VertexIndexCB { int base }       (每submesh base=global-start)
StructuredBuffer<float4> vdata : register(t0);
StructuredBuffer<float4> sdata : register(t1);
Texture2D<float4>        matTex : register(t2);
StructuredBuffer<int4>   subs  : register(t3);

// b0 帧常量 (等价C++ struct见gpu_scene_dx11.cpp SceneFrameCB, 布局逐字段一致)
cbuffer SceneFrameCB : register(b0) {
    float4x4 uVP;         // 列主序 (fbxm::Mat4原样上传); 实例模式不消费
    float3   uCamDir;
    float    _cb0Pad0;
    float4   uLight;      // [lightRoll°, lightPitch°, lightStr, envAmbientCoef]
    float3   uEnv;
    float    _cb0Pad1;
    float4   uAniso;      // [anisoR, anisoG, anisoB, anisoStrength]
    float4   uNorm;       // [useNormalMap, normalStrength, normalFreq, specScale]
    float4   uPbr2;       // [metallic, alphaCutoff, rippleOn, rippleAmp]
    float4   uPbr3;       // [rippleScale, uvWrapU, uvWrapV, instanceMode(1=粒子实例)]
    // ---- #2566 IBL+阴影 (与fs_scene_mesh.hlsl同声明) ----
    float4   uLightVP0;   // 光空间VP矩阵行0 (行主序)
    float4   uLightVP1;
    float4   uLightVP2;
    float4   uLightVP3;
    float4   uIbl;        // [iblOn, iblStrength, shadowOn, shadowStrength]
};

// b1 子网格绘制常量 (VS/FS共用; 等价C++ struct见gpu_scene_dx11.cpp SceneDrawCB)
cbuffer SceneDrawCB : register(b1) {
    int    uSubVertOff;   // 本子网格顶点流偏移
    int    uSubMatIdx;    // 本子网格材质索引(诊断用)
    int    uPass;         // 0=不透明 1=透明硬texel 2=透明软alpha (FS消费)
    int    uMatrixCount;  // 蒙皮矩阵表当前行数(骨+槽) — VS guard越界防护(#2517)
    float4 uMatBase;      // baseColor rgba
    float4 uMatRp;        // [roughness, texFlag(1=有贴图texel直出), alphaMode(0无/1BLEND/2MASK), maskCutoff]
};

struct VsOut {
    float3 vWorld : TEXCOORD0;
    float3 vNrm   : TEXCOORD1;
    float2 vUV    : TEXCOORD2;
    // ---- 粒子实例模式per-instance参数 (查看器路径不写不读) ----
    nointerpolation float4 iLight : TEXCOORD3;   // [roll°,pitch°,str,ambCoef]
    nointerpolation float4 iAniso : TEXCOORD4;   // [R,G,B,strength]
    nointerpolation float4 iNormP : TEXCOORD5;   // [nmOn, nmStrength, -, -]
    nointerpolation float4 iColor : TEXCOORD6;   // rgb=自定义色 w=1启用(0=本色)
    nointerpolation float3 iLdir  : TEXCOORD7;   // 视空间光源方向(单位)
    nointerpolation float  iAlpha : TEXCOORD8;   // 实例alpha(含出生/消亡淡出)
    float4 pos    : SV_POSITION;
};

// 骨纹理取矩阵 (#2517): 寻址模式对齐粒子链 loadBone(vs_particle_mesh, 全厂商
// 长期验证) — 数据依赖索引放 x 坐标(同行连续4像素=线性寻址), y=uniform;
// 矩阵m第c列=像素(bone*4+c, 0) — CPU table零重排直传。旧版(动态索引在y=
// 跨行寻址+无guard)在NVIDIA(anim蒙皮实测崩坏,#2316记载的驱动UB)与WARP
// (win10实测扭曲)上结果互不兼容: 调用方guard(0<=bi<uMatrixCount)同粒子链。
float4x4 loadMat(int boneIdx) {
    return float4x4(
        matTex.Load(int3(boneIdx * 4 + 0, 0, 0)),
        matTex.Load(int3(boneIdx * 4 + 1, 0, 0)),
        matTex.Load(int3(boneIdx * 4 + 2, 0, 0)),
        matTex.Load(int3(boneIdx * 4 + 3, 0, 0)));
}

// ============================================================================
// ---- 粒子实例模式 (#2772: 粒子系统导入3D模型统一走本管线渲染) ----
// uPbr3.w>0.5 时启用: 每实例=一个活粒子(位置/尺寸/轨道姿态/参数来自粒子
// 池+发射器表), 顶点流/材质/贴图与查看器路径共用(t0..t4+t32)。
// 附加绑定(仅实例模式访问, 查看器路径不绑不读):
//   t5  instIdx  meshIdx紧凑实例表(哨兵0xffffffff, 与vs_particle_mesh同源)
//   t6  instPool 粒子池float视图(stride128 SRV, pdF寻址同vs_particle_mesh)
//   t7  instEm   发射器表(14×float4, 布局与uploadEmitterData严格一致)
//   t38 boneTex  骨骼调色板(y=类型行) — 蒙皮类型(vs_particle_mesh t38同构)
//   b3  SkinMeshCB uSkinInfo[64] — 与粒子链b3同一常量缓冲
//   b2  SceneInstanceCB — 本(类型,变体)draw常量(见下方镜像C++注释)
// ============================================================================
StructuredBuffer<uint>   instIdx : register(t5);
struct Pool128I { float4 f[8]; };
StructuredBuffer<Pool128I> instPool : register(t6);
struct EmitterGPUInst {
    float4 posShape, sizeDir, velParams, typeParams, lifeParams, emitParams,
           extraParams, dirCone, windEnv, lightParams, anisoParams, normalWind,
           emitShift, viewParams;
};
StructuredBuffer<EmitterGPUInst> instEm : register(t7);
Texture2D<float4> boneTex : register(t38);
cbuffer SkinMeshCB : register(b3) {
    int4 uSkinInfo[64];   // x=启用 y=矩阵数 z=行(粒子链dispatchGpuSkin同源)
}
// b2 实例绘制常量 (等价C++: gpu_scene_dx11.cpp SceneInstCB, 逐字段一致)
cbuffer SceneInstanceCB : register(b2) {
    int   uInstType;      // 场景模型粒子类型id
    int   uInstVariant;   // 本draw变体号(实例按texIdx-base过滤)
    int   uInstTexBase;   // 类型贴图槽基址(-1=无域)
    int   uInstEmCount;   // 发射器表条目数
    float uInstScreenW;   // 逻辑屏幕宽(数据域px, 正交投影分母)
    float uInstScreenH;   // 逻辑屏幕高(screenScale=H/1080基准)
    float uInstCamDist;   // cameraDist=max(worldH,screenH)*2(vs_particle_mesh同式)
    float uInstScale;     // 静态: fitLength/世界X跨度; 蒙皮: 1(根已含归一化)
    float3 uInstCenter;   // 静态: 世界域AABB中心; 蒙皮: 0
    int   uInstSkeletal;  // 1=蒙皮类型(骨调色板路径)
};
// 全局float下标→粒子池分量 (stride128: 粒子(i>>5)第((i>>2)&7)个float4的(i&3))
float pdF(int i) { return instPool.Load(i >> 5).f[(i >> 2) & 7][i & 3]; }
// 骨调色板取矩阵(y=类型行; mul(v,M)≡列主序M·v, 与vs_particle_mesh loadBone同构)
float4x4 loadBoneInst(int row, int boneIdx) {
    return float4x4(
        boneTex.Load(int3(boneIdx * 4 + 0, row, 0)),
        boneTex.Load(int3(boneIdx * 4 + 1, row, 0)),
        boneTex.Load(int3(boneIdx * 4 + 2, row, 0)),
        boneTex.Load(int3(boneIdx * 4 + 3, row, 0)));
}
// hsl→rgb (vs_particle_mesh同式; h∈[0,1)已除360)
float instGlMod(float a, float b) { return a - b * floor(a / b); }
float3 instHsl2rgb(float h, float l, float s) {
    float C = (1.0 - abs(2.0 * l - 1.0)) * s;
    float X = C * (1.0 - abs(instGlMod(h * 6.0, 2.0) - 1.0));
    float M = l - C * 0.5;
    float3 rgb;
    if (h < 1.0 / 6.0) rgb = float3(C, X, 0.0);
    else if (h < 2.0 / 6.0) rgb = float3(X, C, 0.0);
    else if (h < 3.0 / 6.0) rgb = float3(0.0, C, X);
    else if (h < 4.0 / 6.0) rgb = float3(0.0, X, C);
    else if (h < 5.0 / 6.0) rgb = float3(X, 0.0, C);
    else rgb = float3(C, 0.0, X);
    return rgb + M;
}
VsOut VSMain(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    VsOut o = (VsOut)0;
    // ---- 粒子实例模式 (#2772: 导入3D模型统一管线) ----
    // 与vs_particle_mesh beh17/18分支逐项同构: 哨兵/寿命/类型/变体过滤 →
    // 蒙皮或静态归一化 → 轨道姿态Ry(yaw)·Rx(pitch) → 世界px正交投影(persp=1)
    // + 标准zNdc深度; per-instance参数(光/各向异性/法线/自定义色/alpha)按
    // 粒子归属发射器读取(nointerpolation插值=逐实例常量)。
    if (uPbr3.w > 0.5) {
        int pi = (int)instIdx[iid];
        if (pi == -1) { o.pos = float4(0, -10, 1, 1); return o; }  // 哨兵离屏
        int base = pi * 32;                       // 每粒子32f(128B)
        float life = pdF(base + 7);
        if (life <= 0.0) { o.pos = float4(0, -10, 1, 1); return o; }
        int ft = (int)(pdF(base + 16) + 0.5);
        if (ft != uInstType) { o.pos = float4(0, -10, 1, 1); return o; }
        float texF = pdF(base + 17);
        int fvidx = (uInstTexBase >= 0) ? ((int)(texF + 0.5) - uInstTexBase) : 0;
        if (fvidx != uInstVariant) { o.pos = float4(0, -10, 1, 1); return o; }

        // ---- 顶点(t0/t1与查看器同源; 本子网格偏移uSubVertOff) ----
        int vi = uSubVertOff + (int)vid;
        float4 d0 = vdata[vi * 2 + 0];
        float4 d1 = vdata[vi * 2 + 1];
        float4 bidx = sdata[vi * 2 + 0];
        float4 bw = sdata[vi * 2 + 1];
        float3 P = d0.xyz;
        float3 Nn = d1.yzw;
        float3 sp, sn;
        if (uInstSkeletal != 0 && uSkinInfo[uInstType].x != 0) {
            // 蒙皮: 骨调色板(行=类型行; 根矩阵已含fitLength归一化 — 与粒子链
            // publishGpuSkin/buildGpuSkinAsset同源); mul(v,M)≡列主序M·v
            int row = uSkinInfo[uInstType].z;
            int mc = uSkinInfo[uInstType].y;
            sp = float3(0, 0, 0);
            sn = float3(0, 0, 0);
            if (bw.x > 0.0) { int bi = (int)bidx.x; if (bi >= 0 && bi < mc) { float4x4 M = loadBoneInst(row, bi); sp += bw.x * mul(float4(P, 1.0), M).xyz; sn += bw.x * mul(float4(Nn, 0.0), M).xyz; } }
            if (bw.y > 0.0) { int bi = (int)bidx.y; if (bi >= 0 && bi < mc) { float4x4 M = loadBoneInst(row, bi); sp += bw.y * mul(float4(P, 1.0), M).xyz; sn += bw.y * mul(float4(Nn, 0.0), M).xyz; } }
            if (bw.z > 0.0) { int bi = (int)bidx.z; if (bi >= 0 && bi < mc) { float4x4 M = loadBoneInst(row, bi); sp += bw.z * mul(float4(P, 1.0), M).xyz; sn += bw.z * mul(float4(Nn, 0.0), M).xyz; } }
            if (bw.w > 0.0) { int bi = (int)bidx.w; if (bi >= 0 && bi < mc) { float4x4 M = loadBoneInst(row, bi); sp += bw.w * mul(float4(P, 1.0), M).xyz; sn += bw.w * mul(float4(Nn, 0.0), M).xyz; } }
            float nl = length(sn);
            if (nl > 1e-9) sn /= nl;
        } else {
            // 静态: 顶点已烘焙geometryToWorld世界位 → 中心化+fitLength归一化
            sp = (P - uInstCenter) * uInstScale;
            sn = Nn;
        }

        // ---- 轨道姿态 (fx通道extra2.xy=(yaw,pitch); vs_particle_mesh
        // beh17分支同构: view=Ry(yaw)·Rx(pitch), 行向量mul级联) ----
        float yaw17 = pdF(base + 24);
        float pit17 = pdF(base + 25);
        float cy17 = cos(yaw17), sy17 = sin(yaw17);
        float cp17 = cos(pit17), sp17 = sin(pit17);
        float3x3 mx17 = float3x3(1, 0, 0, 0, cp17, -sp17, 0, sp17, cp17);
        float3x3 my17 = float3x3(cy17, 0, sy17, 0, 1, 0, -sy17, 0, cy17);
        float3 rp = mul(mul(sp, mx17), my17);
        float3 rn = mul(mul(sn, mx17), my17);

        // ---- 世界px + 正交投影 (beh17/18恒persp=1钉平面; 深度=标准
        // zn=0.08·D/zf=2·D公式, 与粒子RT其余真深度pass同深度域) ----
        float3 ppos = float3(pdF(base + 0), pdF(base + 1), pdF(base + 2));
        float size = pdF(base + 3);
        float screenScale = uInstScreenH / 1080.0;
        float3 world = float3(ppos.x + rp.x * size * screenScale,
                              ppos.y + rp.y * size * screenScale,
                              ppos.z + rp.z * size * screenScale);
        float viewZ = uInstCamDist - world.z;
        viewZ = max(viewZ, uInstCamDist * 0.08);
        float znM = uInstCamDist * 0.08;
        float zfM = uInstCamDist * 2.0;
        float zNdc = (zfM + znM) / (zfM - znM)
                   - (2.0 * zfM * znM) / ((zfM - znM) * viewZ);
        o.pos = float4(world.xy / float2(uInstScreenW * 0.5, uInstScreenH * 0.5),
                       zNdc * 0.5 + 0.5, 1.0);
        o.vWorld = world;
        o.vNrm = rn;
        o.vUV = float2(d0.w, d1.x);

        // ---- per-instance参数: 按粒子归属发射器(vs_particle_mesh同源) ----
        int emId = (int)pdF(base + 21);            // extra.y=发射器索引
        float4 lp = float4(0, 0, 0, 0);            // lightParams
        float4 an = float4(0, 0, 0, 0);            // anisoParams
        float4 nw = float4(0, 0, 0, 0);            // normalWind
        float4 tp = float4(0, 0, -1.0, 0.5);       // typeParams(z=hue, w=lightness)
        float alphaEm = 1.0;                       // sizeDir.w
        if (emId >= 0 && emId < uInstEmCount) {
            lp = instEm[emId].lightParams;
            an = instEm[emId].anisoParams;
            nw = instEm[emId].normalWind;
            tp = instEm[emId].typeParams;
            alphaEm = instEm[emId].sizeDir.w;
        }
        // 光照全0兜底(vs_particle_mesh同值)
        if (lp.x == 0.0 && lp.y == 0.0 && lp.z == 0.0 && lp.w == 0.0)
            lp = float4(90.0, 0.0, 1.0, 1.0);
        o.iLight = lp;
        o.iAniso = an;
        o.iNormP = float4(nw.x, nw.y, 0, 0);
        // 光方向(视空间; beh17/18恒平视camPitch=0无旋转 — fsLightDir A/B公式)
        {
            float rr = radians(lp.x);
            float pr = radians(lp.y);
            float cr = cos(rr), sr = sin(rr);
            float3 A = float3(cr * 0.3 - sr * 0.4, sr * 0.3 + cr * 0.4, 0.8);
            float3 B = float3(-cr, sr, 0.0);
            o.iLdir = normalize(cos(pr) * A + sin(pr) * B);
        }
        // 自定义颜色(vs_particle_mesh实时读发射器同源): hue<0=关闭→本色
        float hue = tp.z;
        float lit = tp.w;
        if (hue < 0.0) {
            o.iColor = float4(0, 0, 0, 0);
        } else {
            float satOverride = frac(hue);
            hue = floor(hue);
            float sat = 0.8;                       // 动态类型默认饱和度
            if (satOverride > 0.001) sat = satOverride;
            o.iColor = float4(
                instHsl2rgb(instGlMod(hue, 360.0) / 360.0, lit, sat)
                    * (1.0 + lit * 0.35), 1.0);
        }
        // alpha×出生/消亡淡出(0.66s; 无限寿命豁免出生淡入 — fs_particle_mesh同式)
        float initLife = pdF(base + 10);
        float lifeRatio = life / max(initLife, 0.001);
        float ageSec = (1.0 - lifeRatio) * max(initLife, 0.001);
        float remainSec = lifeRatio * max(initLife, 0.001);
        float birthFade = (initLife >= 9e4) ? 1.0 : smoothstep(0.0, 0.66, ageSec);
        float deathFade = smoothstep(0.0, 0.66, remainSec);
        o.iAlpha = saturate(alphaEm) * birthFade * deathFade;

        // #2566 阴影caster pass(uPass=3): 输出光空间裁剪坐标
        if (uPass == 3) {
            float4x4 svp = float4x4(uLightVP0, uLightVP1, uLightVP2, uLightVP3);
            o.pos = mul(svp, float4(world, 1.0));
        }
        return o;
    }
    int vi = uSubVertOff + (int)vid;
    float4 d0 = vdata[vi * 2 + 0];
    float4 d1 = vdata[vi * 2 + 1];
    float4 bw = sdata[vi * 2 + 1];
    float3 P  = d0.xyz;
    float3 Nn = d1.yzw;
    // GPU蒙皮 (4骨骼展开; #2517: guard+线性x寻址=粒子链验证模式, 见loadMat注)
    // mul(P,M)≡列主序 M·v — loadBone同构: 按行构造的行=CPU列, 需 v·M
    // (#2517根修: 原mul(M,P)=对列主序表转置乘法, bind(identity)不可见,
    //  anim非单位矩阵→转置蒙皮=扭曲残骸)
    float3 sp = float3(0.0, 0.0, 0.0);
    float3 sn = float3(0.0, 0.0, 0.0);
    float4 bidx = sdata[vi * 2 + 0];
    if (bw.x > 0.0) { int bi = (int)bidx.x; if (bi >= 0 && bi < uMatrixCount) { float4x4 M = loadMat(bi); sp += bw.x * mul(float4(P, 1.0), M).xyz; sn += bw.x * mul(float4(Nn, 0.0), M).xyz; } }
    if (bw.y > 0.0) { int bi = (int)bidx.y; if (bi >= 0 && bi < uMatrixCount) { float4x4 M = loadMat(bi); sp += bw.y * mul(float4(P, 1.0), M).xyz; sn += bw.y * mul(float4(Nn, 0.0), M).xyz; } }
    if (bw.z > 0.0) { int bi = (int)bidx.z; if (bi >= 0 && bi < uMatrixCount) { float4x4 M = loadMat(bi); sp += bw.z * mul(float4(P, 1.0), M).xyz; sn += bw.z * mul(float4(Nn, 0.0), M).xyz; } }
    if (bw.w > 0.0) { int bi = (int)bidx.w; if (bi >= 0 && bi < uMatrixCount) { float4x4 M = loadMat(bi); sp += bw.w * mul(float4(P, 1.0), M).xyz; sn += bw.w * mul(float4(Nn, 0.0), M).xyz; } }
    o.vWorld = sp;
    o.vNrm = sn;
    o.vUV = float2(d0.w, d1.x);
    o.pos = mul(uVP, float4(sp, 1.0)); // GL: uVP * vec4(sp, 1.0) (column-major)
    // #2566 阴影深度pass(uPass=3): 输出光空间裁剪坐标 (行主序uLightVP×世界位)
    if (uPass == 3) {
        float4x4 svp = float4x4(uLightVP0, uLightVP1, uLightVP2, uLightVP3);
        o.pos = mul(svp, float4(sp, 1.0));
    }
    return o;
}
