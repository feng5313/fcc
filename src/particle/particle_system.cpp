// ============================================================================
// particle_system.cpp — 粒子系统公共代码 + 默认参数
// ============================================================================
#include "particle_system.h"

namespace particles {

// 全局实例
ParticleSystem* g_particleSystem = nullptr;

bool initParticleSystem(int maxParticles) {
    if (g_particleSystem) return true;
    g_particleSystem = new ParticleSystem();
    if (!g_particleSystem->init(maxParticles)) {
        delete g_particleSystem;
        g_particleSystem = nullptr;
        return false;
    }
    return true;
}

void shutdownParticleSystem() {
    if (g_particleSystem) {
        g_particleSystem->shutdown();
        delete g_particleSystem;
        g_particleSystem = nullptr;
    }
}

// ============================================================================
// 默认物理参数 (每种粒子类型)
// ============================================================================
TypeParams getDefaultParams(ParticleType type) {
    TypeParams p;
    switch (type) {
        case ParticleType::Leaf:
            p.gravity = 2.0f;       // 缓慢下落
            p.drag = 1.5f;          // 高阻力 (飘)
            p.windFactor = 2.5f;    // 受风影响大
            p.sizeBase = 20.0f;
            p.sizeVariance = 8.0f;
            p.lifeBase = 12.0f;
            p.lifeVariance = 5.0f;
            p.speedBase = 0.5f;
            p.rotationSpeed = 2.0f;
            p.turbulenceFactor = 1.5f;
            p.textureIndex = 0;
            break;
        case ParticleType::Petal:
            p.gravity = 1.5f;
            p.drag = 2.0f;
            p.windFactor = 3.0f;    // 花瓣极轻
            p.sizeBase = 15.0f;
            p.sizeVariance = 5.0f;
            p.lifeBase = 15.0f;
            p.lifeVariance = 5.0f;
            p.speedBase = 0.3f;
            p.rotationSpeed = 3.0f;
            p.turbulenceFactor = 2.0f;
            p.textureIndex = 1;
            break;
        case ParticleType::Dandelion:
            p.gravity = 0.5f;
            p.drag = 3.0f;
            p.windFactor = 5.0f;    // 蒲公英种子极轻
            p.sizeBase = 12.0f;
            p.sizeVariance = 4.0f;
            p.lifeBase = 20.0f;
            p.lifeVariance = 10.0f;
            p.speedBase = 0.2f;
            p.rotationSpeed = 1.0f;
            p.turbulenceFactor = 3.0f;
            p.textureIndex = 5; // TEX_DANDELION
            break;
        case ParticleType::Paper:
            p.gravity = 3.0f;
            p.drag = 1.0f;
            p.windFactor = 2.0f;
            p.sizeBase = 25.0f;
            p.sizeVariance = 10.0f;
            p.lifeBase = 10.0f;
            p.lifeVariance = 3.0f;
            p.speedBase = 1.0f;
            p.rotationSpeed = 4.0f; // 翻滚
            p.turbulenceFactor = 1.0f;
            p.textureIndex = 2;
            break;
        case ParticleType::Spark:
            p.gravity = 5.0f;
            p.drag = 0.3f;
            p.windFactor = 0.5f;
            p.sizeBase = 4.0f;
            p.sizeVariance = 2.0f;
            p.lifeBase = 2.0f;
            p.lifeVariance = 1.0f;
            p.speedBase = 5.0f;     // 高速飞溅
            p.speedVariance = 3.0f;
            p.glowIntensity = 1.0f;
            p.buoyancy = -1.0f;     // 向上发射后受重力下落
            p.textureIndex = 10; // TEX_SPARK
            break;
        case ParticleType::Firefly:
            p.gravity = 0.0f;
            p.drag = 0.5f;
            p.windFactor = 0.3f;
            p.sizeBase = 6.0f;
            p.sizeVariance = 2.0f;
            p.lifeBase = 30.0f;
            p.lifeVariance = 10.0f;
            p.speedBase = 0.5f;
            p.rotationSpeed = 0.0f;
            p.glowIntensity = 1.0f;
            p.turbulenceFactor = 2.0f;
            p.textureIndex = 10; // TEX_SPARK (发光点)
            break;
        case ParticleType::Snow:
            p.gravity = 1.0f;
            p.drag = 0.8f;
            p.windFactor = 1.5f;
            p.sizeBase = 10.0f;
            p.sizeVariance = 5.0f;
            p.lifeBase = 15.0f;
            p.lifeVariance = 5.0f;
            p.speedBase = 0.3f;
            p.rotationSpeed = 1.0f;
            p.turbulenceFactor = 1.2f;
            p.textureIndex = 4;
            break;
        case ParticleType::Rain:
            p.gravity = 15.0f;      // 快速下落
            p.drag = 0.1f;
            p.windFactor = 0.5f;
            p.sizeBase = 2.0f;
            p.sizeVariance = 1.0f;
            p.lifeBase = 3.0f;
            p.lifeVariance = 1.0f;
            p.speedBase = 2.0f;
            p.rotationSpeed = 0.0f;
            p.turbulenceFactor = 0.2f;
            p.textureIndex = 6;
            break;
        case ParticleType::Hail:
            p.gravity = 20.0f;      // 重力大
            p.drag = 0.2f;
            p.windFactor = 0.3f;
            p.sizeBase = 8.0f;
            p.sizeVariance = 3.0f;
            p.lifeBase = 4.0f;
            p.lifeVariance = 1.0f;
            p.speedBase = 3.0f;
            p.bounceFactor = 0.5f;
            p.textureIndex = 8;
            break;
        case ParticleType::Lightning:
            p.gravity = 0.0f;
            p.drag = 0.0f;
            p.windFactor = 0.0f;
            p.sizeBase = 30.0f;
            p.sizeVariance = 10.0f;
            p.lifeBase = 0.3f;      // 极短寿命
            p.lifeVariance = 0.1f;
            p.speedBase = 0.0f;
            p.rotationSpeed = 0.0f;
            p.glowIntensity = 2.0f;
            p.textureIndex = 7;
            break;
        case ParticleType::Fire:
            p.gravity = -3.0f;      // 负重力=上升
            p.drag = 1.0f;
            p.windFactor = 1.0f;
            p.sizeBase = 15.0f;
            p.sizeVariance = 8.0f;
            p.lifeBase = 2.0f;
            p.lifeVariance = 1.0f;
            p.speedBase = 1.0f;
            p.buoyancy = 3.0f;      // 热空气上升
            p.rotationSpeed = 5.0f;
            p.turbulenceFactor = 2.5f;
            p.glowIntensity = 0.8f;
            p.textureIndex = 3;
            break;
        case ParticleType::Steam:
            p.gravity = -1.0f;
            p.drag = 2.0f;
            p.windFactor = 1.5f;
            p.sizeBase = 30.0f;
            p.sizeVariance = 10.0f;
            p.lifeBase = 5.0f;
            p.lifeVariance = 2.0f;
            p.speedBase = 0.5f;
            p.buoyancy = 2.0f;
            p.rotationSpeed = 0.5f;
            p.turbulenceFactor = 2.0f;
            p.textureIndex = 9;
            break;
        case ParticleType::Smoke:
            p.gravity = -0.5f;
            p.drag = 1.5f;
            p.windFactor = 2.0f;
            p.sizeBase = 25.0f;
            p.sizeVariance = 10.0f;
            p.lifeBase = 8.0f;
            p.lifeVariance = 3.0f;
            p.speedBase = 0.5f;
            p.buoyancy = 1.5f;
            p.rotationSpeed = 0.3f;
            p.turbulenceFactor = 1.5f;
            p.textureIndex = 11; // TEX_SMOKE
            break;
        case ParticleType::Firework:
            p.gravity = 5.0f;
            p.drag = 0.3f;
            p.windFactor = 0.5f;
            p.sizeBase = 5.0f;
            p.sizeVariance = 3.0f;
            p.lifeBase = 3.0f;
            p.lifeVariance = 1.0f;
            p.speedBase = 8.0f;     // 爆炸初速
            p.speedVariance = 4.0f;
            p.glowIntensity = 1.5f;
            p.rotationSpeed = 0.0f;
            p.textureIndex = 10; // TEX_SPARK (发光)
            break;
        default:
            break;
    }
    return p;
}

} // namespace particles
