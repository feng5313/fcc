#pragma once
// ============================================================================
// particle_collision.h — GPU碰撞检测系统
//
// 三层碰撞检测:
//   1. 窗口边界: CPU通过 GetWindowRect 获取窗口位置/大小 → 传入GPU uniform
//   2. 背景像素边界: GPU亮度梯度边缘检测 (类似像素分析识别线框)
//      → 捕获FBO RGBA内容, Compute Shader计算亮度 L=0.299R+0.587G+0.114B
//      → Sobel梯度检测图像边界和法线方向
//      → 非简单alpha检测: 通过实际像素内容分析边界
//   3. 地面+边界框: 基础碰撞平面
//
// 屏幕碰撞响应: 只造成阻顿(XY减速+Z推开), 粒子3D可绕过2D障碍
//   地面碰撞除外(可完全反弹/停止)
//
// 工作流程:
//   每帧:
//     CPU: GetWindowRect → 更新windowBounds uniform
//     CPU: 将FBO颜色纹理拷贝到碰撞纹理 (RGBA8)
//     GPU: physics CS采样碰撞纹理, 计算亮度→梯度→法线→碰撞响应
// ============================================================================
#include "particle_system.h"
#include <cstdint>

// F#2173: D3D接口前置声明必须在全局作用域(与d3d11.h真实声明同域统一;
// 误入namespace particles会产生独立不完整类型→跨域指针不可转换)
#ifdef FCC_USE_DX11
struct ID3D11Texture2D;
struct ID3D11ShaderResourceView;
#endif

namespace particles {

// ============================================================================
// 碰撞纹理管理
// ============================================================================
class CollisionSystem {
public:
    CollisionSystem() = default;
    ~CollisionSystem();

    // 初始化 (需要GL上下文)
    bool init(int fboW, int fboH);
    void shutdown();

    // 每帧调用: 从当前FBO拷贝RGBA到碰撞纹理
    // 在图像渲染完成后、粒子物理步进前调用
    void captureFromFBO(uint32_t fbo, int fboW, int fboH);

    // 直接上传背景像素数据 (RGBA或BGRA, 左上角原点, Y-down)
    // 用于DX11模式: FBO被清除为透明无可捕获背景, 由调用方直接上传背景数据
    // 数据约定: row 0 = 屏幕顶部, 与shader中 screenUV.y = 1.0 - uv 配合
    // bgra=true时数据为BGRA格式(DX11 backbuffer), 使用GL_BGRA零成本上传
    void uploadBackground(const uint8_t* data, int w, int h, bool bgra = false);

    // 设置窗口边界 (CPU端调用 GetWindowRect 后传入)
    void setWindowBounds(int winX, int winY, int winW, int winH) {
        winX_ = winX; winY_ = winY; winW_ = winW; winH_ = winH;
    }

    // 获取碰撞纹理句柄 (供compute shader绑定)
    uint32_t getCollisionTexture() const { return collisionTex_; }
    uint32_t getCollisionTextureUnit() const { return 4; } // t4 slot
#ifdef FCC_USE_DX11
    // F#2173 DX桥: 碰撞纹理SRV(经setCollisionSrvDX挂粒子系统t36/t33)。
    // 未创建返回nullptr。
    ID3D11ShaderResourceView* collisionSrvDX() const;
#endif

    // 碰撞参数
    float luminanceThreshold = 0.05f;  // 亮度 > 此值=有图像内容
    float bounceFactor = 0.3f;         // 碰撞反弹系数 (XY方向)
    float frictionFactor = 0.7f;       // 碰撞后切向摩擦

    bool isReady() const { return collisionTex_ != 0; }

private:
    uint32_t collisionTex_ = 0; // GL_RGBA8 纹理, 存储完整FBO颜色供亮度分析
                                // DX域: 非0=已创建标志
    int texW_ = 0, texH_ = 0;
#ifdef FCC_USE_DX11
    // F#2173 DX域资源(归本系统; SRV暴露给粒子系统桥位t36/t33)
    ID3D11Texture2D* texD_ = nullptr;
    ID3D11ShaderResourceView* srvD_ = nullptr;
    void ensureTexDX(int w, int h);   // 懒建/尺寸变化重建
#endif

    // 窗口边界 (屏幕坐标)
    int winX_ = 0, winY_ = 0, winW_ = 1920, winH_ = 1080;
};

// 全局碰撞系统
extern CollisionSystem* g_collisionSystem;

bool initCollisionSystem(int fboW, int fboH);
void shutdownCollisionSystem();

} // namespace particles
