#pragma once
// ============================================================================
// fcc — 解码上限与回读像素缓冲状态（DX11 唯一后端）
// GL 后端废弃后从 gl_helpers.h 迁出的存活符号(#2914 序6)。
// g_fboW/g_fboH/g_pixelBuffer 保留原名：插件 ABI 回调 cb_get_texture_pixels /
// cb_get_fbo_size 以"回读缓冲尺寸+像素"语义对外，改名会破坏 ABI 表述。
// C++17 inline 变量：单一定义跨 TU 共享，无需 .cpp。
// ============================================================================

inline int g_maxTextureSize = 16384;   // D3D11 纹理上限，解码降采样基准
inline int g_fboW = 0;                 // 回读像素缓冲宽（main_dx11 启动时记录）
inline int g_fboH = 0;                 // 回读像素缓冲高
inline unsigned char* g_pixelBuffer = nullptr;   // 回读像素缓冲(RGBA8)
// (#3322) 4K 常驻 66MB 无写入者 → 懒分配: 首次被插件回调消费时才分配。
inline unsigned char* ensurePixelBuffer() {
    if (!g_pixelBuffer && g_fboW > 0 && g_fboH > 0)
        g_pixelBuffer = new unsigned char[(size_t)g_fboW * g_fboH * 4];
    return g_pixelBuffer;
}
