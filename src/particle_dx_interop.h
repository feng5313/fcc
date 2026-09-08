#pragma once
// ============================================================================
// GL ↔ DX11 零拷贝粒子叠加 (WGL_NV_DX_interop2)
// 消除 FBO→PBO→CPU→UpdateSubresource 全分辨率回读 (~7ms → ~120fps 瓶颈)
// ============================================================================
#ifdef FCC_USE_DX11

#include <cstdint>

struct ParticleDxInterop {
  bool available = false;
  uint32_t dxTexId = 0; // dx11DrawFullscreen 用
  int w = 0, h = 0;
  unsigned int glFbo = 0;
  unsigned int glTex = 0; // registered name (GL_TEXTURE_2D)
  unsigned int glDepthRb = 0; // #1837 z-fighting根治: FBO深度附件(24bit), DX共享不含它
  void* dxDevice = nullptr; // HANDLE
  void* dxObject = nullptr; // HANDLE registered object
  void* d3dTex = nullptr;   // ID3D11Texture2D* (owned by dxTexId map)
  bool mutexHeld = false;
};

/// 探测并加载 WGL_NV_DX_interop2 入口 (需当前 GL 上下文)
bool particleInteropProbe();

/// 打开/关闭与 D3D11 device 的互操作
bool particleInteropOpen(ParticleDxInterop& io);
void particleInteropClose(ParticleDxInterop& io);

/// 确保共享纹理尺寸匹配；失败则 available=false
bool particleInteropEnsureSize(ParticleDxInterop& io, int w, int h);

/// Lock → 绑定 FBO（调用方在此 GL 渲染）→ Unlock GL（mutex 仍持有，Copy 后再 Unlock）
bool particleInteropBegin(ParticleDxInterop& io);
void particleInteropEnd(ParticleDxInterop& io);
void particleInteropUnlock(ParticleDxInterop& io);

#endif
