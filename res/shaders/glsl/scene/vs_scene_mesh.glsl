#version 430 core
// ============================================================================
// vs_scene_mesh.glsl — 通用GPU场景渲染 VS (#1876 纯GPU渲染架构)
//
// 顶点数据全部驻留SSBO (统一8float布局=2×vec4, 与粒子mesh SSBO同构):
//   [xyz,u] [v,nx,ny,nz]
// GPU蒙皮: 每顶点4骨骼索引+权重 (SSBO), 蒙皮矩阵表逐帧上传 (bind列主序mat4[]):
//   weighted: p' = Σ w_k · M[bone_k] · p   (与CPU skinMesh逐项同构)
//   非蒙皮mesh: 顶点bidx=该mesh槽位(节点矩阵×geometryToWorld), w=(1,0,0,0)
// 法线: mat3变换后VS内不归一(插值), FS归一 — CPU同语义
// ============================================================================
layout(std430, binding=0) buffer VBuf   { vec4 vdata[]; };   // 2/顶点
layout(std430, binding=1) buffer SkinBuf { vec4 sdata[]; };  // 2/顶点 [bidx][w]
layout(std430, binding=2) buffer MatBuf  { mat4 mats[]; };   // 蒙皮/槽矩阵表
layout(std430, binding=3) buffer SubBuf  { ivec4 subs[]; };  // (vertOff,vertCnt,matIdx,-)

uniform mat4 uVP;
uniform int uSubVertOff;   // 本子网格顶点流偏移
uniform int uSubMatIdx;    // 本子网格材质索引(诊断用)

out vec3 vWorld;
out vec3 vNrm;
out vec2 vUV;

void main(){
    int vi = uSubVertOff + gl_VertexID;
    vec4 d0 = vdata[vi*2+0];
    vec4 d1 = vdata[vi*2+1];
    vec4 bw = sdata[vi*2+1];
    vec3 P = d0.xyz;
    vec3 Nn = d1.yzw;
    // GPU蒙皮 (4骨骼展开 — 避免部分驱动动态循环索引mat4退化)
    vec3 sp = vec3(0.0);
    vec3 sn = vec3(0.0);
    if (bw.x > 0.0) { mat4 M = mats[int(sdata[vi*2+0].x)]; sp += bw.x*(M*vec4(P,1.0)).xyz; sn += bw.x*(M*vec4(Nn,0.0)).xyz; }
    if (bw.y > 0.0) { mat4 M = mats[int(sdata[vi*2+0].y)]; sp += bw.y*(M*vec4(P,1.0)).xyz; sn += bw.y*(M*vec4(Nn,0.0)).xyz; }
    if (bw.z > 0.0) { mat4 M = mats[int(sdata[vi*2+0].z)]; sp += bw.z*(M*vec4(P,1.0)).xyz; sn += bw.z*(M*vec4(Nn,0.0)).xyz; }
    if (bw.w > 0.0) { mat4 M = mats[int(sdata[vi*2+0].w)]; sp += bw.w*(M*vec4(P,1.0)).xyz; sn += bw.w*(M*vec4(Nn,0.0)).xyz; }
    vWorld = sp;
    vNrm = sn;
    vUV = vec2(d0.w, d1.x);
    gl_Position = uVP * vec4(sp, 1.0);
}
