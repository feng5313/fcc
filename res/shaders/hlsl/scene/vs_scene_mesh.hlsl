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
//   t2 = MatTex  Texture2D<float4> 4×N (RGBA32F) 蒙皮/槽矩阵表 — **#2316骨纹理**:
//        每行1矩阵, 行r像素c=矩阵第c列(m[r*16+c*4..+3], 零重排直传);
//        数据依赖索引的StructuredBuffer访问NVIDIA驱动行为未定义(读错行=
//        蒙皮塌形, Intel宽容), 且本机fxc/D3DCompile旧版拒NonUniformResourceIndex
//        (X3535); 纹理Load动态坐标=GPU原生寻址能力, SM4起全厂商标准保证
//        (SM3.0时代bone texture行业标准方案)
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
};

// b1 子网格绘制常量 (VS/FS共用; 等价C++ struct见gpu_scene_dx11.cpp SceneDrawCB)
cbuffer SceneDrawCB : register(b1) {
    int    uSubVertOff;   // 本子网格顶点流偏移
    int    uSubMatIdx;    // 本子网格材质索引(诊断用)
    int    uPass;         // 0=不透明 1=透明硬texel 2=透明软alpha (FS消费)
    float  _cb1Pad0;
    float4 uMatBase;      // baseColor rgba
    float4 uMatRp;        // [roughness, texFlag(1=有贴图texel直出), -, -]
};

struct VsOut {
    float3 vWorld : TEXCOORD0;
    float3 vNrm   : TEXCOORD1;
    float2 vUV    : TEXCOORD2;
    float4 pos    : SV_POSITION;
};

// 骨纹理取矩阵: 行=boneIdx, 像素c=矩阵第c列 (列主序, mul(M,v)即GLSL M*v)
float4x4 loadMat(int boneIdx) {
    return float4x4(
        matTex.Load(int3(0, boneIdx, 0)),
        matTex.Load(int3(1, boneIdx, 0)),
        matTex.Load(int3(2, boneIdx, 0)),
        matTex.Load(int3(3, boneIdx, 0)));
}

VsOut VSMain(uint vid : SV_VertexID) {
    VsOut o;
    int vi = uSubVertOff + (int)vid;
    float4 d0 = vdata[vi * 2 + 0];
    float4 d1 = vdata[vi * 2 + 1];
    float4 bw = sdata[vi * 2 + 1];
    float3 P  = d0.xyz;
    float3 Nn = d1.yzw;
    // GPU蒙皮 (4骨骼展开; 骨纹理动态行取矩阵=标准寻址, 见绑定表t2注)
    float3 sp = float3(0.0, 0.0, 0.0);
    float3 sn = float3(0.0, 0.0, 0.0);
    float4 bidx = sdata[vi * 2 + 0];
    if (bw.x > 0.0) { float4x4 M = loadMat((int)bidx.x); sp += bw.x * mul(M, float4(P, 1.0)).xyz; sn += bw.x * mul(M, float4(Nn, 0.0)).xyz; }
    if (bw.y > 0.0) { float4x4 M = loadMat((int)bidx.y); sp += bw.y * mul(M, float4(P, 1.0)).xyz; sn += bw.y * mul(M, float4(Nn, 0.0)).xyz; }
    if (bw.z > 0.0) { float4x4 M = loadMat((int)bidx.z); sp += bw.z * mul(M, float4(P, 1.0)).xyz; sn += bw.z * mul(M, float4(Nn, 0.0)).xyz; }
    if (bw.w > 0.0) { float4x4 M = loadMat((int)bidx.w); sp += bw.w * mul(M, float4(P, 1.0)).xyz; sn += bw.w * mul(M, float4(Nn, 0.0)).xyz; }
    o.vWorld = sp;
    o.vNrm = sn;
    o.vUV = float2(d0.w, d1.x);
    o.pos = mul(uVP, float4(sp, 1.0)); // GL: uVP * vec4(sp, 1.0) (column-major)
    return o;
}
