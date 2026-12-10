#pragma once
// ============================================================================
// mesh_cut_gpu.h — GPU mesh任意切割独立模块 (#2605风主#12343/#12345)
//
// 能力: 一份源mesh(展开三角形流) + N个cell(每cell≤8个任意半空间) →
//   N个独立mesh, 单次compute dispatch完成(D3D11 CS 5.0):
//   - 三角形细分任意切割: Sutherland-Hodgman半空间裁剪, 穿越三角形被
//     平面精确分裂(交点插值+吸附切割面), 绝无整三角丢弃/贴网格边规则剖分
//   - 每= Voronoi中分面(任意斜向)→N个不规则碎片mesh; 也可以是任意
//     手工平面组(关卡破坏/切片)
//   - 结果驻GPU(outV为StructuredBuffer<float4>, 2×float4/顶点, 与粒子
//     meshVerts t4打包(x,y,z,u|v,nx,ny,nz)同构) — 渲染端可零拷贝绑定
//   - 性能: 5000面mesh单刀切割GPU耗时<0.03ms(@2080Ti, selfTest基准)
//
// 线程模型: 全部接口仅owner(主渲染)线程调用(#2217/#2228铁律: 设备
// Create*/immediate context归主线程)。无内部锁(单线程语义)。
//
// 独立性: 不依赖ParticleSystem — 仅依赖 g_dx11 设备 + dx11CompileShader
// (磁盘缓存) + shaderMgr 源码定位。器物碎片碎裂链路接入是后续独立步骤。
// ============================================================================
#include <d3d11.h>

namespace particles {
namespace meshcut {

constexpr int kMaxCells = 16;         // 单次cut最大独立mesh数
constexpr int kMaxPlanesPerCell = 8;  // 每cell最大半空间数

// 一个独立输出mesh = 一组半空间的交(dot(n,x)<d保留侧)
struct CutCell {
    // planes[i]=(nx,ny,nz,d); 未用槽位须(n,0,0,1e30)(恒保留)
    float planes[kMaxPlanesPerCell][4] = {};
    int planeCount = 0;
};

// 幂等初始化(owner线程): 编译cs_mesh_cut.hlsl(dx11CompileShader磁盘缓存)
// + 建常驻cbuffer。false=编译/设备不可用(模块禁用, cut恒false)
bool init();
void shutdown();
bool ready();

// 源mesh上传: verts=triCount*3顶点×8float [x,y,z,u,v,nx,ny,nz]
// (展开三角形流, 与setMeshData的t4展开流同构); 内部按需(重)建缓冲
bool setSource(const float* verts, int triCount);

// 切割成cellCount个独立mesh — 单次dispatch(tid.x=tri, tid.y=cell):
//   u0=outV(每cell区域[cell*outCapVerts, +counts)), u1=counts(原子追加)
// outCapVerts=srcTriCount*27(绝对最坏: 每三角3+8裁剪顶点→扇9三角27顶点),
// 超容量三角整体丢弃(数学上不可达, 防御性边界)。
// 返回false=未init/源空/参数非法。
// 注: dispatch前counts清零(UpdateSubresource, 16 int); 调用方若需CPU侧
// 计数/区间须显式readbackCounts()(一次staging回读)。
bool cut(const CutCell* cells, int cellCount);

// 上次cut的cell计数回读(staging; 一次性诊断/接入用)。
// out[i]=cell i追加顶点数(0..outCapVerts)。返回false=回读失败
bool readbackCounts(int* outCounts /*[cellCount]*/, int cellCount);

// 上次cut结果: 全部cell输出流(2×float4/顶点; cell i区域=
// [cellRegion(i).vertBase, +vertCount) 顶点, 由readbackCounts后的
// CPU副本驱动 — 未回读时vertCount=-1)
struct CellRegion { int vertBase; int vertCount; };
CellRegion cellRegion(int cell);

// 输出流SRV(StructuredBuffer<float4>, stride16) — 渲染端零拷贝绑定
ID3D11ShaderResourceView* resultSrv();
// 计数缓冲(GPU驻留; CopyStructureCount/着色器直读接入用)
ID3D11Buffer* countsBuf();

// (refine3 项18f) 按需 compact: 结果消费完毕后释放大 out 缓冲
// (cellCount×(srcTriCount×27)顶点×2 float4, 容量不变不复原=用完仍常驻);
// counts 小缓冲保留; 下次 cut() 自动重建。调用后 resultSrv()=null、
// cellRegion 恒 {-1,-1} — 消费方须已读完。
void compactOutput();

// staging回读单个cell顶点流(vertCount*8float, 同setSource布局)。
// outVerts8f容量≥cellRegion(cell).vertCount*8
bool readbackCell(int cell, float* outVerts8f, int capVerts);

// 自测+基准(FCC_MESH_CUT_TEST=1启动钩子调用; 也可诊断RPC手调):
//   1) 正确性: 5000面UV球 × {单任意平面, 5-cell Voronoi(随机站点中分面)}
//      GPU结果staging回读 与 CPU参考实现(同文件, 算法同构)逐cell比对:
//      顶点数相等 + 面积和相等(1e-4相对) + 顶点多重集(排序量化)相等(2e-3)
//   2) 性能: 5000面单刀 ×200次(timestamp query对, 单disjoint窗取中位)
//      预算0.030ms(@2080Ti口径); 附带6-cell(器物典型)耗时
//   结果dbgPrint("MESHCUT ..."), 返回=全部通过
bool selfTest();

} // namespace meshcut
} // namespace particles
