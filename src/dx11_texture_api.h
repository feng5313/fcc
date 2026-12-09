#pragma once
// ============================================================================
// dx11_texture_api.h — DX11 纹理管理接口（extern "C" 单一声明源）
// 定义位于 render_backend_dx11.cpp；消费方 include 本头，禁止手抄声明（#3168 项12）。
// ============================================================================
#include <cstdint>

extern "C" {

/// 按 texId 取 SRV（未登记返回 nullptr）
void* dx11GetTextureSRV(uint32_t handle);

/// RGBA 上传建纹理（g_backend 缺失返回 0）
uint32_t dx11CreateTexture(const uint8_t* rgba, int w, int h);

/// 流式纹理（分块上传通道 #2351；g_backend 缺失返回 0）
uint32_t dx11CreateStreamingTexture(int w, int h);

/// 空 RGBA8 纹理（DEFAULT+SRV/RT 绑定；失败返回 0）
uint32_t dx11CreateColorTexture(int w, int h);

/// 纹理间 CopyResource（须同尺寸；失败返回 false）
bool dx11CopyTexture(uint32_t dstId, uint32_t srcId);

/// 销毁纹理（external 条目只摘登记不 Release，SRV 生命周期归 owner）
void dx11DestroyTexture(uint32_t handle);

/// 更新已登记纹理像素
void dx11UpdateTexture(uint32_t handle, const uint8_t* rgba, int w, int h);

/// F#2173: 外部SRV直挂登记(粒子RT直通合成, 附录A#0) — external条目
/// destroy只摘登记不Release(SRV生命周期归owner)
uint32_t dx11AdoptExternalSrv(void* srv, int w, int h);

}  // extern "C"