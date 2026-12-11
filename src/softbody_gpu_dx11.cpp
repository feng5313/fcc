// ============================================================================
// softbody_gpu_dx11.cpp — GPU布料物理引擎 (DX11 Compute Shader)
//
// 核心技术:
//   1. 粒子数据全部驻留GPU显存 (RWStructuredBuffer)
//   2. Verlet积分: 1线程/粒子, 完美并行
//   3. PBD约束: 约束图着色(CPU预计算) → 每色组1次dispatch, 组内无冲突
//   4. 碰撞: GPU空间哈希
//   5. 渲染: CS写位移缓冲, VS读取, 零CPU回读
// ============================================================================

#include "dx11_context.h"
#include "log.h"
#include "softbody_gpu.h"
#include "softbody_render.h"
#include "shader_manager.h"  // shader 外部文件加载+热重载

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <mutex>
#include <vector>

namespace sbgpu {

GPUState g_gpuState;

// 通用float4结构
struct f4 {
  float x, y, z, w;
};

// ============================================================================
// HLSL Compute Shaders
// ============================================================================

// CS1: Verlet积分 — 1线程/活跃粒子 + GPU端交互(poke/drag)
// shader 外部化 — 源码见 res/shaders/hlsl/softbody/cs_verlet.hlsl (shaderMgr 加载+热重载)
static const char* kCS_Verlet() { return shaderMgr::getSource("hlsl/softbody/cs_verlet.hlsl", "softbody"); }
// CS2: PBD距离约束 — 1线程/约束
// 调用者保证同一次dispatch内的约束无共享粒子
// shader 外部化 — 源码见 res/shaders/hlsl/softbody/cs_pbd.hlsl (shaderMgr 加载+热重载)
static const char* kCS_PBD() { return shaderMgr::getSource("hlsl/softbody/cs_pbd.hlsl", "softbody"); }
// CS3: 渲染输出 — 物理坐标→NDC, z=预计算domeZ(从bufDomeZ直接读取)
// 重力补偿: 自由质点的稳态下垂 offsetY=g*mass/k 在渲染时减去
// shader 外部化 — 源码见 res/shaders/hlsl/softbody/cs_render.hlsl (shaderMgr 加载+热重载)
static const char* kCS_Render() { return shaderMgr::getSource("hlsl/softbody/cs_render.hlsl", "softbody"); }
// CS3b: 全图布料双线性插值输出 (混合模式: physDiv < meshDiv)
// shader 外部化 — 源码见 res/shaders/hlsl/softbody/cs_render_bilinear.hlsl (shaderMgr 加载+热重载)
static const char* kCS_RenderBilinear() { return shaderMgr::getSource("hlsl/softbody/cs_render_bilinear.hlsl", "softbody"); }
// CS4a/4b: 人脸/静物绑定区刚性投影 — 全区精确平均位移+保留平均速度(惯性)
// physActive>=10 标记绑定粒子 (10+regionId); 固定点缩放 1e6 原子累加
// bufAccum 布局: 每区 5 个 int → [sumDx, sumDy, sumVx, sumVy, count]
// shader 外部化 — 源码见 res/shaders/hlsl/softbody/cs_bind_rigid_accum.hlsl (shaderMgr 加载+热重载)
static const char* kCS_BindRigidAccum() { return shaderMgr::getSource("hlsl/softbody/cs_bind_rigid_accum.hlsl", "softbody"); }
// shader 外部化 — 源码见 res/shaders/hlsl/softbody/cs_bind_rigid_apply.hlsl (shaderMgr 加载+热重载)
static const char* kCS_BindRigidApply() { return shaderMgr::getSource("hlsl/softbody/cs_bind_rigid_apply.hlsl", "softbody"); }
// ============================================================================
// DX11 资源
// ============================================================================
static ID3D11ComputeShader *s_csVerlet = nullptr;
static ID3D11ComputeShader *s_csPBD = nullptr;
static ID3D11ComputeShader *s_csRender = nullptr;
static ID3D11ComputeShader *s_csRenderBilinear = nullptr;
static ID3D11ComputeShader *s_csBindRigidAccum = nullptr;
static ID3D11ComputeShader *s_csBindRigidApply = nullptr;

static ID3D11Buffer *s_bufPos = nullptr;
static ID3D11Buffer *s_bufPrev = nullptr;
static ID3D11Buffer *s_bufCon = nullptr;
static ID3D11Buffer *s_bufRender = nullptr;
static ID3D11Buffer *s_bufBindAccum = nullptr; // int4×64 绑定区累加

static ID3D11UnorderedAccessView *s_uavPos = nullptr;
static ID3D11UnorderedAccessView *s_uavPrev = nullptr;
static ID3D11UnorderedAccessView *s_uavRender = nullptr;
static ID3D11UnorderedAccessView *s_uavBindAccum = nullptr;
static ID3D11ShaderResourceView *s_srvPos = nullptr;
static ID3D11ShaderResourceView *s_srvPrev = nullptr;
static ID3D11ShaderResourceView *s_srvCon = nullptr;
static ID3D11ShaderResourceView *s_srvRender = nullptr;
static ID3D11Buffer *s_bufDome = nullptr;
static ID3D11ShaderResourceView *s_srvDome = nullptr;
static int s_domeCount = 0;
static ID3D11Buffer *s_bufDomeZ = nullptr;
static ID3D11ShaderResourceView *s_srvDomeZ = nullptr;
// per-particle baked physics (springK, dampRate, gravity, active)
static ID3D11Buffer *s_bufParticlePhys = nullptr;
static ID3D11ShaderResourceView *s_srvParticlePhys = nullptr;
// per-particle dynamic z buffer (3D Verlet integration)
static ID3D11Buffer *s_bufPz = nullptr;
static ID3D11UnorderedAccessView *s_uavPz = nullptr;
static ID3D11ShaderResourceView *s_srvPz = nullptr;

static ID3D11Buffer *s_cbufParams = nullptr;
// (#3298 refine3项14) PBD每色描述符批量化缓冲 + stepIndex SRV视图批量化 —
// 消除每(iter×color)/(substep)一次Map
static ID3D11Buffer *s_bufPBDColors = nullptr;
static ID3D11ShaderResourceView *s_srvPBDColors[16] = {};
static ID3D11Buffer *s_bufStepIdx = nullptr;
static ID3D11ShaderResourceView *s_srvStep[16] = {};

static int s_maxParticles = 0;
static int s_maxConstraints = 0;
static int s_bufRenderSize = 0;
// (#2361四方格根治) Render CS真实dispatch计数 — 绑定守卫依据(见renderBufferReady)
static unsigned s_renderDispatchCount = 0;
static const int kMaxBindRegions = 64;

// 原子标志: initGPU可能从后台线程和主线程同时调用
// 用once_flag确保只初始化一次
static std::once_flag s_gpuInitFlag;
static bool s_gpuReady = false;
static ID3D11Buffer *s_stagingBuf = nullptr;
static int s_stagingSize = 0;

// 约束着色信息: colorStarts[c] = 约束缓冲中的起始索引, colorCounts[c] = 数量
static std::vector<uint32_t> s_colorStarts;
static std::vector<uint32_t> s_colorCounts;
static int s_numColors = 0;

// ============================================================================
// 工具函数
// ============================================================================
static ID3D11ComputeShader *compileCS(const char *src, const char *name) {
  // getSource 判空双保险 — shader 文件缺失时 shaderMgr::getSource
  // 返回 nullptr(dx11CompileShader 已判空, 此处给出更精准的组名诊断),
  // initGPUImpl 后续聚合计查走 CPU 回退, 不崩溃。
  if (!src || !src[0]) {
    dbgPrint("[GPU布料] CS 源码缺失(跳过编译): %s — shaders/softbody 未部署或被删除\n",
             name);
    return nullptr;
  }
  ID3DBlob *blob = nullptr;
  if (!dx11CompileShader(src, "main", "cs_5_0", &blob)) {
    dbgPrint("[GPU布料] CS编译失败: %s\n", name);
    return nullptr;
  }
  ID3D11ComputeShader *cs = nullptr;
  g_dx11.device->CreateComputeShader(blob->GetBufferPointer(),
                                     blob->GetBufferSize(), nullptr, &cs);
  blob->Release();
  return cs;
}

static ID3D11Buffer *createSB(UINT count, UINT stride) {
  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = count * stride;
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
  bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
  bd.StructureByteStride = stride;
  ID3D11Buffer *buf = nullptr;
  g_dx11.device->CreateBuffer(&bd, nullptr, &buf);
  return buf;
}

static ID3D11UnorderedAccessView *createUAV(ID3D11Buffer *buf) {
  D3D11_BUFFER_DESC bd;
  buf->GetDesc(&bd);
  D3D11_UNORDERED_ACCESS_VIEW_DESC d = {};
  d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  d.Buffer.NumElements = bd.ByteWidth / bd.StructureByteStride;
  ID3D11UnorderedAccessView *uav = nullptr;
  g_dx11.device->CreateUnorderedAccessView(buf, &d, &uav);
  return uav;
}

static ID3D11ShaderResourceView *createSRV(ID3D11Buffer *buf) {
  D3D11_BUFFER_DESC bd;
  buf->GetDesc(&bd);
  D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
  d.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
  d.Buffer.NumElements = bd.ByteWidth / bd.StructureByteStride;
  ID3D11ShaderResourceView *srv = nullptr;
  g_dx11.device->CreateShaderResourceView(buf, &d, &srv);
  return srv;
}

// ============================================================================
// initGPU
// ============================================================================
// initGPU实现（实际初始化逻辑）
static void initGPUImpl() {
  if (!g_dx11.device) {
    dbgPrint("[GPU布料] DX11设备未就绪\n");
    return;
  }

  s_csVerlet = compileCS(kCS_Verlet(), "Verlet");
  s_csPBD = compileCS(kCS_PBD(), "PBD");
  s_csRender = compileCS(kCS_Render(), "Render");
  s_csRenderBilinear = compileCS(kCS_RenderBilinear(), "RenderBilinear");
  s_csBindRigidAccum = compileCS(kCS_BindRigidAccum(), "BindRigidAccum");
  s_csBindRigidApply = compileCS(kCS_BindRigidApply(), "BindRigidApply");
  if (!s_csVerlet || !s_csPBD || !s_csRender || !s_csRenderBilinear ||
      !s_csBindRigidAccum || !s_csBindRigidApply) {
    dbgPrint("[GPU布料] CS编译失败\n");
    return;
  }

  D3D11_BUFFER_DESC cbd = {};
  cbd.Usage = D3D11_USAGE_DYNAMIC;
  cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  cbd.ByteWidth = 160; // 10 float4 (p0~p9)
  g_dx11.device->CreateBuffer(&cbd, nullptr, &s_cbufParams);

  // (#3298 refine3项14) PBD每色描述符缓冲(16色×32B, DEFAULT+SRV, 每帧
  // UpdateSubresource一次) + 按色FirstElement视图(shader恒读[0])
  {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 16 * 32;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 32;
    g_dx11.device->CreateBuffer(&bd, nullptr, &s_bufPBDColors);
    for (int c = 0; c < 16 && s_bufPBDColors; c++) {
      D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
      sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
      sd.Buffer.FirstElement = c;
      sd.Buffer.NumElements = 1;
      g_dx11.device->CreateShaderResourceView(s_bufPBDColors, &sd, &s_srvPBDColors[c]);
    }
    // stepIndex常量缓冲(0..15) + 按substep FirstElement视图
    UINT stepInit[16];
    for (int i = 0; i < 16; i++) stepInit[i] = (UINT)i;
    bd.ByteWidth = 16 * 4;
    bd.StructureByteStride = 4;
    D3D11_SUBRESOURCE_DATA sd0 = {stepInit, 0, 0};
    g_dx11.device->CreateBuffer(&bd, &sd0, &s_bufStepIdx);
    for (int i = 0; i < 16 && s_bufStepIdx; i++) {
      D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
      svd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
      svd.Buffer.FirstElement = i;
      svd.Buffer.NumElements = 1;
      g_dx11.device->CreateShaderResourceView(s_bufStepIdx, &svd, &s_srvStep[i]);
    }
  }

  // 绑定区累加缓冲 (int × 64区 × 5: dx,dy,vx,vy,count)
  {
    s_bufBindAccum = createSB(kMaxBindRegions * 5, 4);
    s_uavBindAccum = createUAV(s_bufBindAccum);
  }

  s_gpuReady = true;
  dbgPrint("[GPU布料] DX11 Compute Shader 初始化成功\n");
}

// 热重载 — 只重编 CS, 缓冲/UAV/常量全部保留。
// 先编好新的再释放旧的: 任一失败时保留旧对象继续渲染。
// 调用线程约束(#2217): 仅owner线程 — 主程序=gen暖机线程(无Present并发,
// pollHotReload路径)或主线程; 热重载中心走compileShadersGPUBg(bg纯编译)
// +mainThreadPost(adoptShadersGPU)分离路径(见hot_reload.cpp)。
bool reloadShadersGPU() {
  if (!g_dx11.device) return false;
  SbShaderBuild b;
  if (!compileShadersGPUBg(b)) return false;
  adoptShadersGPU(b);
  return true;
}

// ---- 资源热重载: softbody组 后台编译/主线程换装 ----
// #2217/#2228铁律: blob形态 — bg纯D3DCompile, Create*Shader归主线程。
void SbShaderBuild::release() {
  if (verlet) verlet->Release();
  if (pbd) pbd->Release();
  if (render) render->Release();
  if (renderBilinear) renderBilinear->Release();
  if (bindRigidAccum) bindRigidAccum->Release();
  if (bindRigidApply) bindRigidApply->Release();
  *this = SbShaderBuild{};
}

// 任意线程: **纯D3DCompile产blob**(零设备Create\*调用, #2217/#2228铁律:
// Create*Shader与主线程Present并发在NVIDIA驱动有崩溃路径 — 旧注释
// "无线程标志=安全"已被#2228实证推翻); 源码锁内拷贝防悬挂。
// (#2349) 6条并行编译(原逐条串行; flags=0与既有磁盘缓存键逐位一致)。
bool compileShadersGPUBg(SbShaderBuild &b) {
  struct Item { const char *rel; ID3DBlob **out; const char *name; };
  std::string s[6];
  Item items[6] = {
      {"hlsl/softbody/cs_verlet.hlsl", &b.verlet, "Verlet"},
      {"hlsl/softbody/cs_pbd.hlsl", &b.pbd, "PBD"},
      {"hlsl/softbody/cs_render.hlsl", &b.render, "Render"},
      {"hlsl/softbody/cs_render_bilinear.hlsl", &b.renderBilinear, "RenderBilinear"},
      {"hlsl/softbody/cs_bind_rigid_accum.hlsl", &b.bindRigidAccum, "BindRigidAccum"},
      {"hlsl/softbody/cs_bind_rigid_apply.hlsl", &b.bindRigidApply, "BindRigidApply"},
  };
  std::vector<Dx11ShTask> tasks;
  std::vector<ID3DBlob **> dst;
  std::vector<const char *> names;
  tasks.reserve(6); dst.reserve(6); names.reserve(6);
  for (int i = 0; i < 6; i++) {
    if (!shaderMgr::getSourceCopy(items[i].rel, "softbody", s[i])) {
      dbgPrint("[GPU布料] 热重载bg: CS 源文件缺失 %s\n", items[i].rel);
      b.release();
      return false;
    }
    Dx11ShTask t;
    t.src = s[i]; t.entry = "main"; t.target = "cs_5_0"; t.flags = 0;
    dst.push_back(items[i].out); names.push_back(items[i].name);
    tasks.push_back(std::move(t));
  }
  std::vector<ID3DBlob *> blobs;
  if (!dx11CompileShadersParallel(tasks, blobs)) {
    for (size_t i = 0; i < tasks.size(); i++)
      if (!blobs[i])
        dbgPrint("[GPU布料] 热重载bg: CS编译失败 %s, 保留旧shader\n", names[i]);
    for (auto *p : blobs) if (p) p->Release();
    b.release();
    return false;
  }
  for (size_t i = 0; i < tasks.size(); i++) *dst[i] = blobs[i];
  return true;
}

// 主线程: 换装 — blob→Create*Shader(本线程)+释放旧CS+采纳新
// (失败/不完整产物自清保留旧; 全有或全无)。
void adoptShadersGPU(SbShaderBuild &b) {
  if (!g_dx11.device) {   // 设备未建/已回收: 放弃换装(防御)
    b.release();
    return;
  }
  if (!b.verlet || !b.pbd || !b.render || !b.renderBilinear ||
      !b.bindRigidAccum || !b.bindRigidApply) {
    b.release();
    return;
  }
  ID3D11ComputeShader *mk[6] = {};
  bool ok = true;
  ID3DBlob *blobs[6] = {b.verlet, b.pbd, b.render, b.renderBilinear,
                        b.bindRigidAccum, b.bindRigidApply};
  for (int i = 0; i < 6 && ok; i++)
    ok = SUCCEEDED(g_dx11.device->CreateComputeShader(
                       blobs[i]->GetBufferPointer(), blobs[i]->GetBufferSize(),
                       nullptr, &mk[i]))
         && mk[i];
  if (!ok) {   // Create失败(设备移除等): 放弃换装保留旧
    for (auto *p : mk)
      if (p) p->Release();
    dbgPrint("[GPU布料] 热重载: blob→Create*Shader失败, 保留旧shader\n");
    b.release();
    return;
  }
  if (s_csVerlet) s_csVerlet->Release();
  if (s_csPBD) s_csPBD->Release();
  if (s_csRender) s_csRender->Release();
  if (s_csRenderBilinear) s_csRenderBilinear->Release();
  if (s_csBindRigidAccum) s_csBindRigidAccum->Release();
  if (s_csBindRigidApply) s_csBindRigidApply->Release();
  s_csVerlet = mk[0];
  s_csPBD = mk[1];
  s_csRender = mk[2];
  s_csRenderBilinear = mk[3];
  s_csBindRigidAccum = mk[4];
  s_csBindRigidApply = mk[5];
  b.release();   // blob已Create消费, 释放+防调用方重复Release
  dbgPrint("[GPU布料] 热重载成功\n");
}

bool initGPU() {
  // call_once确保多线程安全：后台线程和uploadParticles不会同时初始化
  std::call_once(s_gpuInitFlag, initGPUImpl);
  return s_gpuReady;
}

int precompileShaders() {
  // (#2424) 组内并行: 串行收集任务(getSourceCopy 锁内拷贝 — getSource 裸
  // 指针跨调用可被并发热重载悬挂)→并行编译。只写磁盘缓存, 不
  // CreateComputeShader(安装/编译期可用)。标签=rel 路径。
  static const char* const kRels[] = {
      "hlsl/softbody/cs_verlet.hlsl", "hlsl/softbody/cs_pbd.hlsl",
      "hlsl/softbody/cs_render.hlsl", "hlsl/softbody/cs_render_bilinear.hlsl",
      "hlsl/softbody/cs_bind_rigid_accum.hlsl",
      "hlsl/softbody/cs_bind_rigid_apply.hlsl"};
  std::vector<Dx11ShTask> tasks;
  tasks.reserve(6);
  for (const char* rel : kRels) {
    Dx11ShTask t;
    if (!shaderMgr::getSourceCopy(rel, "softbody", t.src)) continue;
    t.entry = "main";
    t.target = "cs_5_0";
    t.label = rel;
    tasks.push_back(std::move(t));
  }
  return dx11PrecompileTasksParallel(tasks);
}

// ============================================================================
// uploadParticles + uploadConstraints
// ============================================================================
void uploadParticles(const GPUParticleInit *particles, int count, int gridDiv,
                     int physDiv, bool fullMeshMode) {
  if (!s_gpuReady && !initGPU())
    return;

  int need = fullMeshMode ? (physDiv * physDiv) : (gridDiv * gridDiv);

  if (need > s_maxParticles) {
    if (s_bufPos) {
      s_bufPos->Release();
      s_bufPos = nullptr;
    }
    if (s_bufPrev) {
      s_bufPrev->Release();
      s_bufPrev = nullptr;
    }
    if (s_uavPos) {
      s_uavPos->Release();
      s_uavPos = nullptr;
    }
    if (s_uavPrev) {
      s_uavPrev->Release();
      s_uavPrev = nullptr;
    }
    if (s_srvPos) {
      s_srvPos->Release();
      s_srvPos = nullptr;
    }
    if (s_srvPrev) {
      s_srvPrev->Release();
      s_srvPrev = nullptr;
    }

    s_bufPos = createSB(need, 16);
    s_bufPrev = createSB(need, 16);
    s_uavPos = createUAV(s_bufPos);
    s_uavPrev = createUAV(s_bufPrev);
    s_srvPos = createSRV(s_bufPos);
    s_srvPrev = createSRV(s_bufPrev);
    s_maxParticles = need;
  }

  int renderCount = gridDiv * gridDiv;
  if (renderCount > s_bufRenderSize) {
    if (s_bufRender) {
      s_bufRender->Release();
      s_bufRender = nullptr;
    }
    if (s_uavRender) {
      s_uavRender->Release();
      s_uavRender = nullptr;
    }
    if (s_srvRender) {
      s_srvRender->Release();
      s_srvRender = nullptr;
    }

    s_bufRender = createSB(renderCount, 16);
    s_uavRender = createUAV(s_bufRender);
    s_srvRender = createSRV(s_bufRender);
    s_bufRenderSize = renderCount;
  }

  // 上传粒子数据 —
  // 必须填充整个GPU缓冲区大小（pDstBox=nullptr时D3D11拷贝整个缓冲区）
  int uploadCount = std::max(need, s_maxParticles);
  std::vector<f4> posData(uploadCount), prevData(uploadCount);
  for (int i = 0; i < uploadCount; i++) {
    if (i < count) {
      auto &p = particles[i];
      posData[i] = {p.px, p.py, p.boundaryFade, p.invMass};
      prevData[i] = {p.prevX, p.prevY, p.restX, p.restY};
    } else {
      posData[i] = {0, 0, 0, -1.0f}; // inactive
      prevData[i] = {0, 0, 0, 0};
    }
  }
  g_dx11.context->UpdateSubresource(s_bufPos, 0, nullptr, posData.data(), 0, 0);
  g_dx11.context->UpdateSubresource(s_bufPrev, 0, nullptr, prevData.data(), 0,
                                    0);

  // 上传per-particle 烘焙物理参数 + dynamic z (bufPz)
  {
    int metaCount = std::max(uploadCount, 1);
    if (!s_bufParticlePhys) {
      s_bufParticlePhys = createSB(metaCount, 16);
      s_srvParticlePhys = createSRV(s_bufParticlePhys);
    } else {
      D3D11_BUFFER_DESC bd;
      s_bufParticlePhys->GetDesc(&bd);
      if ((int)bd.ByteWidth / 16 < metaCount) {
        if (s_bufParticlePhys) { s_bufParticlePhys->Release(); s_bufParticlePhys = nullptr; }
        if (s_srvParticlePhys) { s_srvParticlePhys->Release(); s_srvParticlePhys = nullptr; }
        s_bufParticlePhys = createSB(metaCount, 16);
        s_srvParticlePhys = createSRV(s_bufParticlePhys);
      }
    }
    std::vector<f4> physData(metaCount);
    for (int i = 0; i < metaCount; i++) {
      if (i < count) {
        auto &pt = particles[i];
        physData[i] = {pt.physSpringK, pt.physDampRate, pt.physGravity, pt.physActive};
      } else {
        physData[i] = {0, 0, 0, -1.0f};
      }
    }
    g_dx11.context->UpdateSubresource(s_bufParticlePhys, 0, nullptr,
                                      physData.data(), 0, 0);

    // bufPz: dynamic z-coordinate, initialized to domeZ (rest z)
    if (!s_bufPz || s_maxParticles < metaCount) {
      if (s_bufPz) { s_bufPz->Release(); s_bufPz = nullptr; }
      if (s_uavPz) { s_uavPz->Release(); s_uavPz = nullptr; }
      if (s_srvPz) { s_srvPz->Release(); s_srvPz = nullptr; }
    }
    if (!s_bufPz) {
      s_bufPz = createSB(metaCount, 16); // float4 = 16 bytes (RWStructuredBuffer<float4> in shader)
      s_uavPz = createUAV(s_bufPz);
      s_srvPz = createSRV(s_bufPz);
    }
    // pz data uploaded from uploadDomeZ (called after uploadParticles)
  }

  g_gpuState.gridDiv = gridDiv;
  g_gpuState.physDiv = fullMeshMode ? physDiv : gridDiv;
  g_gpuState.particleCount = need;
  g_gpuState.active = true;
}

// 穹顶数据上传: 每条曲线 = center.x, center.y, radiusX, radiusY (NDC)
void uploadDomeData(const float *domeData, int domeCount) {
  if (!s_gpuReady)
    return;
  s_domeCount = domeCount;

  if (s_bufDome) {
    s_bufDome->Release();
    s_bufDome = nullptr;
  }
  if (s_srvDome) {
    s_srvDome->Release();
    s_srvDome = nullptr;
  }

  if (s_domeCount > 0) {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = s_domeCount * 16; // 动态大小, 每条曲线 float4
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 16;
    g_dx11.device->CreateBuffer(&bd, nullptr, &s_bufDome);

    // 上传数据
    std::vector<f4> ddata(s_domeCount, {0, 0, 0, 0});
    for (int i = 0; i < s_domeCount; i++)
      ddata[i] = {domeData[i * 4], domeData[i * 4 + 1], domeData[i * 4 + 2],
                  domeData[i * 4 + 3]};
    g_dx11.context->UpdateSubresource(s_bufDome, 0, nullptr, ddata.data(), 0,
                                      0);

    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.NumElements = s_domeCount;
    g_dx11.device->CreateShaderResourceView(s_bufDome, &sd, &s_srvDome);
  }
}

// 穹顶z预计算数据上传 (rebuild时调用)
void uploadDomeZ(const float *domeZ, int count) {
  if (!s_gpuReady || count <= 0)
    return;

  if (s_bufDomeZ) {
    s_bufDomeZ->Release();
    s_bufDomeZ = nullptr;
  }
  if (s_srvDomeZ) {
    s_srvDomeZ->Release();
    s_srvDomeZ = nullptr;
  }

  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = count * 4; // float per particle
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
  bd.StructureByteStride = 4;
  g_dx11.device->CreateBuffer(&bd, nullptr, &s_bufDomeZ);
  g_dx11.context->UpdateSubresource(s_bufDomeZ, 0, nullptr, domeZ, 0, 0);

  D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
  sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
  sd.Buffer.NumElements = count;
  g_dx11.device->CreateShaderResourceView(s_bufDomeZ, &sd, &s_srvDomeZ);

  // Initialize bufPz with domeZ values (rest z = initial z position)
  if (s_bufPz) {
    // bufPz 大小 = s_maxParticles (由 uploadParticles 创建)
    // UpdateSubresource(pDstBox=nullptr) 要求源数据 = 目标缓冲区大小
    int pzCount = s_maxParticles;
    if (pzCount < count) pzCount = count;
    std::vector<f4> pzData(pzCount);
    for (int i = 0; i < pzCount; i++) {
      if (i < count)
        pzData[i] = {domeZ[i], domeZ[i], 0.0f, 0.0f}; // x=current z, y=prev z
      else
        pzData[i] = {0, 0, 0, 0};
    }
    g_dx11.context->UpdateSubresource(s_bufPz, 0, nullptr, pzData.data(), 0, 0);
  }
}

// 约束上传 + 图着色
// constraints: 每个元素 = (p0, p1, restLength)
void uploadConstraints(const int *conP0, const int *conP1, const float *conRest,
                       int conCount) {
  if (!s_gpuReady)
    return;

  // 1. 构建约束缓冲
  if (conCount > s_maxConstraints) {
    if (s_bufCon) {
      s_bufCon->Release();
      s_bufCon = nullptr;
    }
    if (s_srvCon) {
      s_srvCon->Release();
      s_srvCon = nullptr;
    }
    s_bufCon = createSB(conCount, 16);
    s_srvCon = createSRV(s_bufCon);
    s_maxConstraints = conCount;
  }

  // 上传约束数据 float4(p0, p1, restLength, 0) — 必须填充整个GPU缓冲区大小
  int uploadConCount = std::max(conCount > 0 ? conCount : 1, s_maxConstraints);
  std::vector<f4> conData(uploadConCount);
  for (int i = 0; i < uploadConCount; i++) {
    if (i < conCount) {
      conData[i] = {(float)conP0[i], (float)conP1[i], conRest[i], 0.0f};
    } else {
      conData[i] = {0, 0, 0, 0}; // dummy
    }
  }
  if (conCount > 0) {
    g_dx11.context->UpdateSubresource(s_bufCon, 0, nullptr, conData.data(), 0,
                                      0);
  }

  // 2. 贪心图着色: 相邻约束(共享粒子)不同色
  // 构建每个粒子的约束列表
  int maxPidx = 0;
  for (int i = 0; i < conCount; i++) {
    maxPidx = std::max(maxPidx, std::max(conP0[i], conP1[i]));
  }
  std::vector<std::vector<int>> particleCons(maxPidx + 1);
  for (int i = 0; i < conCount; i++) {
    particleCons[conP0[i]].push_back(i);
    particleCons[conP1[i]].push_back(i);
  }

  std::vector<int> conColor(conCount, -1);
  int maxColor = 0;
  for (int ci = 0; ci < conCount; ci++) {
    int p0 = conP0[ci], p1 = conP1[ci];
    // 找出已被使用的颜色
    bool used[16] = {};
    for (int cj : particleCons[p0]) {
      if (conColor[cj] >= 0 && conColor[cj] < 16)
        used[conColor[cj]] = true;
    }
    for (int cj : particleCons[p1]) {
      if (conColor[cj] >= 0 && conColor[cj] < 16)
        used[conColor[cj]] = true;
    }
    // 分配最小可用颜色
    int c = 0;
    while (c < 16 && used[c])
      c++;
    conColor[ci] = c;
    maxColor = std::max(maxColor, c);
  }
  s_numColors = maxColor + 1;

  // 3. 按颜色重排约束
  s_colorStarts.assign(s_numColors, 0);
  s_colorCounts.assign(s_numColors, 0);
  for (int c = 0; c < s_numColors; c++)
    s_colorCounts[c] = (int)std::count(conColor.begin(), conColor.end(), c);

  s_colorStarts[0] = 0;
  for (int c = 1; c < s_numColors; c++)
    s_colorStarts[c] = s_colorStarts[c - 1] + s_colorCounts[c - 1];

  std::vector<int> writePos(s_numColors, 0);
  for (int c = 1; c < s_numColors; c++)
    writePos[c] = s_colorStarts[c];

  // 按颜色重排约束 — 同样填充到GPU缓冲区大小
  std::vector<f4> sortedCon(uploadConCount);
  for (int i = 0; i < uploadConCount; i++) {
    sortedCon[i] = {0, 0, 0, 0}; // dummy placeholder
  }
  for (int ci = 0; ci < conCount; ci++) {
    int c = conColor[ci];
    int dst = writePos[c]++;
    sortedCon[dst] = {(float)conP0[ci], (float)conP1[ci], conRest[ci], 0.0f};
  }
  if (conCount > 0) {
    g_dx11.context->UpdateSubresource(s_bufCon, 0, nullptr, sortedCon.data(), 0,
                                      0);
  }
}

// ============================================================================
// stepPhysics
// ============================================================================
void stepPhysics(const GPUPhysicsParams &params) {
  // --cpu 时绝不允许走到这里; 若触发即路径被绕过
  if (isForceCPUSoftBody()) {
    dbgPrint("[FATAL] sbgpu::stepPhysics 在 --cpu 下被调用 — 柔体后端被绕过\n");
    std::abort();
  }
  if (!s_gpuReady || !g_gpuState.active)
    return;
  auto *ctx = g_dx11.context;
  gpuDbgRegister(kGpuDbgSbSolver, "sb_solver");
  GPU_DBG_SCOPE(kGpuDbgSbSolver);   // (#2354) GPU求解全段: Verlet+PBD迭代+绑定刚性投影+渲染输出

  // 上传参数
  struct CB {
    float p0[4], p1[4], p2[4], p3[4], p4[4], p5[4], p6[4], p7[4], p8[4], p9[4];
  } cb;
  cb.p0[0] = params.dt2;
  cb.p0[1] = params.damping;
  cb.p0[2] = params.gravity;
  cb.p0[3] = params.springK;
  cb.p1[0] = params.dragInf;
  cb.p1[1] = params.imageVelX;
  cb.p1[2] = params.imageVelY;
  cb.p1[3] = params.domeHeight;
  cb.p2[0] = params.invScale;
  cb.p2[1] = (float)params.gridDiv;
  cb.p2[2] = (float)params.physDiv;
  cb.p2[3] = (float)params.particleCount;
  cb.p3[0] = (float)params.fullMeshMode;
  cb.p3[1] = (float)params.interactType;
  cb.p3[2] = params.interactU;
  cb.p3[3] = params.interactV;
  cb.p4[0] = params.interactStrength;
  cb.p4[1] = params.interactRadius;
  cb.p4[2] = params.interactTargetX;
  cb.p4[3] = params.interactTargetY;
  cb.p5[0] = params.interactDragStr;
  cb.p5[1] = 1.0f / params.invScale;
  cb.p5[2] = params.curveSpringK;
  cb.p5[3] = params.curveGravity;
  cb.p6[0] = (float)params.domeCount;
  cb.p6[1] = params.curveDamping;
  cb.p6[2] = params.imgAspect;
  cb.p6[3] = 0; // stepIndex(已迁SRV视图, 此槽保留布局占位)
  cb.p7[0] = params.windForceX;
  cb.p7[1] = params.windForceY;
  cb.p7[2] = params.windActive;
  cb.p7[3] = params.windClothBoost;
  cb.p8[0] = params.windWavelength;
  cb.p8[1] = params.windFrequency;
  cb.p8[2] = params.windTime;
  cb.p8[3] = params.windAffectsCloth;
  // 布料专用风力 (气动方向, 仅作用于布料粒子)
  cb.p9[0] = params.windClothForceX;
  cb.p9[1] = params.windClothForceY;
  cb.p9[2] = params.windClothActive;
  cb.p9[3] = params.dt; // 子步dt → 粒子 dampRate 烘焙回放

  float kcorr = 1.0f - powf(1.0f - params.stiffness,
                            1.0f / std::max(1, params.iterations));
  float kcorrCurve = 1.0f - powf(1.0f - params.curveStiffness,
                                 1.0f / std::max(1, params.iterations));

  ID3D11UnorderedAccessView *nullUAVs2[] = {nullptr, nullptr};
  ID3D11UnorderedAccessView *nullUAV1[] = {nullptr};

  D3D11_MAPPED_SUBRESOURCE mp;

  // (#3298 refine3项14) PBD每色描述符批量化: 每帧一次UpdateSubresource上传
  // 全部颜色槽位 — 消除每(iter×color)一次Map
  if (!params.clothRigid && s_bufPBDColors) {
    struct PBDDescCpu {
      float kcorr, kcorrCurve, maxStretchSB, maxStretchCloth;
      uint32_t start, count, pad0, pad1;
    } descs[16] = {};
    for (int c = 0; c < s_numColors && c < 16; c++) {
      descs[c].kcorr = kcorr;
      descs[c].kcorrCurve = kcorrCurve;
      descs[c].maxStretchSB = params.maxStretchSB;
      descs[c].maxStretchCloth = params.maxStretchCloth;
      descs[c].start = s_colorStarts[c];
      descs[c].count = s_colorCounts[c];
    }
    ctx->UpdateSubresource(s_bufPBDColors, 0, nullptr, descs, 0, 0);
  }

  // clothRigid: 跳过所有物理计算, 直接渲染rest位置
  if (!params.clothRigid) {
    // params CB每帧一次上传(stepIndex已迁SRV视图, substep间无变化)
    if (SUCCEEDED(
            ctx->Map(s_cbufParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
      memcpy(mp.pData, &cb, sizeof(cb));
      ctx->Unmap(s_cbufParams, 0);
    }
    for (int step = 0; step < params.substeps; step++) {
      // === Verlet ===
      ctx->CSSetShader(s_csVerlet, nullptr, 0);
      ctx->CSSetConstantBuffers(0, 1, &s_cbufParams);
      // UAV: u0=pos, u1=prev, u2=pz
      ID3D11UnorderedAccessView *uavs3[] = {s_uavPos, s_uavPrev, s_uavPz};
      ctx->CSSetUnorderedAccessViews(0, 3, uavs3, nullptr);
      ID3D11ShaderResourceView *srvPhys = s_srvParticlePhys;
      if (srvPhys)
        ctx->CSSetShaderResources(2, 1, &srvPhys);
      ID3D11ShaderResourceView *srvDomeZ = s_srvDomeZ;
      if (srvDomeZ)
        ctx->CSSetShaderResources(3, 1, &srvDomeZ);
      // (#3298) stepIndex经按substep FirstElement视图绑定(t4)
      if (s_bufStepIdx)
        ctx->CSSetShaderResources(4, 1, &s_srvStep[std::min(step, 15)]);
      ctx->Dispatch((params.particleCount + 127) / 128, 1, 1);
      ID3D11UnorderedAccessView *nullUAVs3[] = {nullptr, nullptr, nullptr};
      ctx->CSSetUnorderedAccessViews(0, 3, nullUAVs3, nullptr);
      ID3D11ShaderResourceView *nullSRVs2[] = {nullptr, nullptr};

      // === PBD ===
      for (int iter = 0; iter < params.iterations; iter++) {
        for (int c = 0; c < s_numColors; c++) {
          uint32_t cnt = s_colorCounts[c];
          if (cnt == 0)
            continue;

          ctx->CSSetShader(s_csPBD, nullptr, 0);
          ctx->CSSetConstantBuffers(0, 1, &s_cbufParams);
          ctx->CSSetShaderResources(0, 1, &s_srvCon);
          // (#3298) 每色描述符经按色FirstElement视图绑定(t1), 无Map
          if (s_srvPBDColors[c])
            ctx->CSSetShaderResources(1, 1, &s_srvPBDColors[c]);
          ID3D11UnorderedAccessView *uav1[] = {s_uavPos};
          ctx->CSSetUnorderedAccessViews(0, 1, uav1, nullptr);
          ctx->Dispatch((cnt + 255) / 256, 1, 1);
          ctx->CSSetUnorderedAccessViews(0, 1, nullUAV1, nullptr);
        }
      }
    }
  } // endif !clothRigid

  // === 人脸/静物绑定区刚性投影 (全区精确平均位移) ===
  if (!params.clothRigid && s_csBindRigidAccum && s_csBindRigidApply &&
      s_srvParticlePhys && s_uavBindAccum) {
    // 清零累加缓冲
    int zeros[kMaxBindRegions * 5] = {};
    g_dx11.context->UpdateSubresource(s_bufBindAccum, 0, nullptr, zeros, 0, 0);

    ID3D11UnorderedAccessView *uavsBind[] = {s_uavPos, s_uavPrev, s_uavBindAccum};
    ID3D11ShaderResourceView *srvPhysBind = s_srvParticlePhys;
    ctx->CSSetConstantBuffers(0, 1, &s_cbufParams);
    ctx->CSSetUnorderedAccessViews(0, 3, uavsBind, nullptr);
    ctx->CSSetShaderResources(2, 1, &srvPhysBind);

    ctx->CSSetShader(s_csBindRigidAccum, nullptr, 0);
    ctx->Dispatch((params.particleCount + 63) / 64, 1, 1);

    ctx->CSSetShader(s_csBindRigidApply, nullptr, 0);
    ctx->Dispatch((params.particleCount + 63) / 64, 1, 1);

    ID3D11UnorderedAccessView *nullUAVsBind[] = {nullptr, nullptr, nullptr};
    ctx->CSSetUnorderedAccessViews(0, 3, nullUAVsBind, nullptr);
    ID3D11ShaderResourceView *nullSRVBind[] = {nullptr};
    ctx->CSSetShaderResources(2, 1, nullSRVBind);
  }

  // === 渲染输出 ===
  // mode 1(纯全图布料) 和 mode 2(混合) 都用Bilinear(physDiv可能<gridDiv)
  bool useBilinear = (params.fullMeshMode > 0);
  ctx->CSSetShader(useBilinear ? s_csRenderBilinear : s_csRender, nullptr, 0);
  ctx->CSSetConstantBuffers(0, 1, &s_cbufParams);
  ctx->CSSetShaderResources(0, 1, &s_srvPos);
  ctx->CSSetShaderResources(1, 1, &s_srvPrev);
  // t2 = 预计算的domeZ (rebuild时上传)
  if (s_srvDomeZ)
    ctx->CSSetShaderResources(2, 1, &s_srvDomeZ);
  ID3D11UnorderedAccessView *outUAV[] = {s_uavRender};
  ctx->CSSetUnorderedAccessViews(0, 1, outUAV, nullptr);

  int rCount = params.gridDiv * params.gridDiv;
  ctx->Dispatch((rCount + 63) / 64, 1, 1);
  // (#2361四方格根治) Render输出已真实写入 — 绑定守卫消费此计数:
  // stepPhysics在!s_gpuReady/!active时静默早退(680行), 绑定侧若不知情
  // 照常setDeformBuffer→VS读未写buffer=垃圾顶点位移=图片裂2×2四块
  // (win10 WARP实锤+rebuild窗口期active翻转=四块↔正常闪烁, 风主17:01)。
  s_renderDispatchCount++;

  // 清理
  ID3D11ShaderResourceView *nullSRVs[] = {nullptr, nullptr, nullptr};
  ctx->CSSetShaderResources(0, 3, nullSRVs);
  ctx->CSSetUnorderedAccessViews(0, 1, nullUAV1, nullptr);
  ctx->CSSetShader(nullptr, nullptr, 0);

}

void shutdownGPU() {
#define REL(x)                                                                 \
  if (x) {                                                                     \
    x->Release();                                                              \
    x = nullptr;                                                               \
  }
  REL(s_csVerlet);
  REL(s_csPBD);
  REL(s_csRender);
  REL(s_csRenderBilinear);
  REL(s_csBindRigidAccum);
  REL(s_csBindRigidApply);
  REL(s_bufPos);
  REL(s_bufPrev);
  REL(s_bufCon);
  REL(s_bufRender);
  REL(s_bufBindAccum);
  REL(s_bufDome);
  REL(s_bufDomeZ);
  REL(s_uavPos);
  REL(s_uavPrev);
  REL(s_uavRender);
  REL(s_uavBindAccum);
  REL(s_srvPos);
  REL(s_srvPrev);
  REL(s_srvCon);
  REL(s_srvRender);
  REL(s_srvDome);
  REL(s_srvDomeZ);
  REL(s_bufParticlePhys);
  REL(s_bufPz);
  REL(s_uavPz);
  REL(s_srvPz);
  REL(s_srvParticlePhys);
  REL(s_cbufParams);
  REL(s_bufPBDColors);
  for (int c = 0; c < 16; c++) {
    if (s_srvPBDColors[c]) { s_srvPBDColors[c]->Release(); s_srvPBDColors[c] = nullptr; }
    if (s_srvStep[c]) { s_srvStep[c]->Release(); s_srvStep[c] = nullptr; }
  }
  REL(s_bufStepIdx);
  if (s_stagingBuf) {
    s_stagingBuf->Release();
    s_stagingBuf = nullptr;
  }
#undef REL
  s_gpuReady = false;
  s_maxParticles = s_maxConstraints = s_bufRenderSize = 0;
  s_renderDispatchCount = 0;   // (#2361) shutdown后绑定守卫回到未写状态
  g_gpuState.active = false;
}

bool isAvailable() { return s_gpuReady; }
void *getRenderSRV() { return (void *)s_srvRender; }

// (#2361四方格根治) deform绑定守卫: CS链就绪+Render至少真实dispatch过一次
// +buffer容量覆盖请求顶点数。false=绑定侧必须解绑(VS退化用mesh平坦顶点,
// flatVBO已无条件上传) — 防VS读未写/越界buffer的垃圾顶点位移。
bool renderBufferReady(int needCount) {
  return s_gpuReady && s_renderDispatchCount > 0 && s_srvRender != nullptr &&
         s_bufRenderSize >= needCount;
}

// ============================================================================
// readbackPositions — GPU→CPU回读渲染位置
// ============================================================================
bool readbackPositions(float *outXyz, int maxCount, int startIdx) {
  if (!s_gpuReady || !s_bufRender)
    return false;

  int need = s_bufRenderSize;
  if (need > maxCount)
    need = maxCount;
  UINT byteSize = need * 16; // float4 per vertex

  // 创建/重建staging buffer
  if (!s_stagingBuf || s_stagingSize < (int)(s_bufRenderSize * 16)) {
    if (s_stagingBuf) {
      s_stagingBuf->Release();
      s_stagingBuf = nullptr;
    }
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = s_bufRenderSize * 16;
    bd.Usage = D3D11_USAGE_STAGING;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    bd.MiscFlags = 0;
    g_dx11.device->CreateBuffer(&bd, nullptr, &s_stagingBuf);
    s_stagingSize = s_bufRenderSize * 16;
  }

  // GPU→staging copy
  g_dx11.context->CopyResource(s_stagingBuf, s_bufRender);

  // Map & read
  D3D11_MAPPED_SUBRESOURCE mp;
  if (FAILED(g_dx11.context->Map(s_stagingBuf, 0, D3D11_MAP_READ, 0, &mp))) {
    return false;
  }

  const float *src = (const float *)mp.pData;
  for (int i = 0; i < need; i++) {
    int si = startIdx + i;
    if (si >= s_bufRenderSize)
      break;
    outXyz[i * 3 + 0] = src[si * 4 + 0];
    outXyz[i * 3 + 1] = src[si * 4 + 1];
    outXyz[i * 3 + 2] = src[si * 4 + 2];
  }
  g_dx11.context->Unmap(s_stagingBuf, 0);
  return true;
}

// Debug: read back raw physics particle data (bufPos) for diagnostics
bool readbackParticles(float *outXYZW, int maxCount) {
  if (!s_gpuReady || !s_bufPos)
    return false;
  int count = std::min(maxCount, s_maxParticles);
  if (!s_stagingBuf || s_stagingSize < (int)(s_maxParticles * 16)) {
    if (s_stagingBuf) { s_stagingBuf->Release(); s_stagingBuf = nullptr; }
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = s_maxParticles * 16;
    bd.Usage = D3D11_USAGE_STAGING;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    g_dx11.device->CreateBuffer(&bd, nullptr, &s_stagingBuf);
    s_stagingSize = s_maxParticles * 16;
  }
  g_dx11.context->CopyResource(s_stagingBuf, s_bufPos);
  D3D11_MAPPED_SUBRESOURCE mp;
  if (FAILED(g_dx11.context->Map(s_stagingBuf, 0, D3D11_MAP_READ, 0, &mp)))
    return false;
  const float *src = (const float *)mp.pData;
  for (int i = 0; i < count; i++) {
    outXYZW[i*4+0] = src[i*4+0]; // px
    outXYZW[i*4+1] = src[i*4+1]; // py
    outXYZW[i*4+2] = src[i*4+2]; // boundaryFade
    outXYZW[i*4+3] = src[i*4+3]; // invMass
  }
  g_dx11.context->Unmap(s_stagingBuf, 0);
  return true;
}

// ============================================================================
// updateParticlesGPU — 批量增量更新粒子到GPU (poke/drag后调用)
// 只更新受影响粒子的pos和prev, 不重置其他粒子的GPU物理状态
// ============================================================================
static ID3D11Buffer *s_batchStage = nullptr;
static int s_batchStageSize = 0;

void updateParticlesGPU(const GPUParticleInit *particles, const int *indices,
                        int count) {
  if (!s_gpuReady || !s_bufPos || count <= 0)
    return;

  // 创建/重建staging buffer (够大就行)
  int needSize = s_maxParticles * 16;
  if (!s_batchStage || s_batchStageSize < needSize) {
    if (s_batchStage) {
      s_batchStage->Release();
      s_batchStage = nullptr;
    }
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = needSize;
    bd.Usage = D3D11_USAGE_STAGING;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    g_dx11.device->CreateBuffer(&bd, nullptr, &s_batchStage);
    s_batchStageSize = needSize;
  }

  // 读GPU当前pos
  g_dx11.context->CopyResource(s_batchStage, s_bufPos);
  D3D11_MAPPED_SUBRESOURCE mp;
  if (FAILED(g_dx11.context->Map(s_batchStage, 0, D3D11_MAP_READ, 0, &mp)))
    return;

  // 修改受影响粒子的pos.xy
  f4 *posData = (f4 *)mp.pData;
  for (int i = 0; i < count; i++) {
    int idx = indices[i];
    if (idx < 0 || idx >= s_maxParticles)
      continue;
    posData[idx].x = particles[idx].px;
    posData[idx].y = particles[idx].py;
    // 保留z(boundaryFade)和w(invMass)
  }
  g_dx11.context->Unmap(s_batchStage, 0);

  // 写回GPU pos
  g_dx11.context->CopyResource(s_bufPos, s_batchStage);

  // 同理更新prev
  g_dx11.context->CopyResource(s_batchStage, s_bufPrev);
  if (SUCCEEDED(g_dx11.context->Map(s_batchStage, 0, D3D11_MAP_READ, 0, &mp))) {
    f4 *prevData = (f4 *)mp.pData;
    for (int i = 0; i < count; i++) {
      int idx = indices[i];
      if (idx < 0 || idx >= s_maxParticles)
        continue;
      prevData[idx].x = particles[idx].prevX;
      prevData[idx].y = particles[idx].prevY;
      // 保留zw(restXY)
    }
    g_dx11.context->Unmap(s_batchStage, 0);
  }
  g_dx11.context->CopyResource(s_bufPrev, s_batchStage);
}

} // namespace sbgpu

