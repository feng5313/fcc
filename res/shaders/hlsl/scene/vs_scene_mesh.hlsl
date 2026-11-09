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
    float4x4 uVP;         // 列主序 (fbxm::Mat4原样上传)
    float3   uCamDir;
    float    _cb0Pad0;
    float4   uLight;      // [lightRoll°, lightPitch°, lightStr, envAmbientCoef]
    float3   uEnv;
    float    _cb0Pad1;
    float4   uAniso;      // [anisoR, anisoG, anisoB, anisoStrength]
    float4   uNorm;       // [useNormalMap, normalStrength, normalFreq, specScale]
    float4   uPbr2;       // [metallic, alphaCutoff, rippleOn, rippleAmp]
    float4   uPbr3;       // [rippleScale, uvWrapU, uvWrapV, -]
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

VsOut VSMain(uint vid : SV_VertexID) {
    VsOut o;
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
