// ============================================================================
// particle_system.cpp - particle system common code + default params
// ============================================================================
#include "particle_system.h"
#include "particle_textures.h"

namespace particles {

// global instance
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
// Default physics params per particle type
// ============================================================================
TypeParams getDefaultParams(ParticleType type) {
    TypeParams p;
    switch (type) {
        case ParticleType::Leaf:
            p.drag = 0.015f;
            p.windFactor = 2.5f;
            p.sizeBase = 35.0f;
            p.sizeVariance = 12.0f;
            p.lifeBase = 12.0f;
            p.lifeVariance = 5.0f;
            p.speedBase = 15.0f;
            p.speedVariance = 10.0f;
            p.rotationSpeed = 2.0f;
            p.turbulenceFactor = 1.5f;
            p.textureIndex = TEX_LEAF_BASE;
            break;
        case ParticleType::Petal:
            p.gravity = 250.0f;
            p.drag = 0.040f;
            p.windFactor = 3.0f;
            p.sizeBase = 28.0f;
            p.sizeVariance = 10.0f;
            p.lifeBase = 15.0f;
            p.lifeVariance = 5.0f;
            p.speedBase = 8.0f;
            p.speedVariance = 5.0f;
            p.rotationSpeed = 3.0f;
            p.turbulenceFactor = 2.0f;
            p.textureIndex = TEX_PETAL_BASE;
            break;
        case ParticleType::Dandelion:
            p.gravity = 80.0f;    // mass=0: shader中gravity=0, 此值仅用于非mass路径
            p.drag = 0.030f;
            p.windFactor = 5.0f;
            p.sizeBase = 18.0f;
            p.sizeVariance = 6.0f;
            p.lifeBase = 20.0f;
            p.lifeVariance = 10.0f;
            p.speedBase = 3.0f;
            p.speedVariance = 2.0f;
            p.rotationSpeed = 1.0f;
            p.turbulenceFactor = 3.0f;
            p.textureIndex = TEX_DAND_BASE;
            break;
        case ParticleType::Paper:
            p.gravity = 600.0f;
            p.drag = 0.010f;
            p.windFactor = 2.0f;
            p.sizeBase = 40.0f;
            p.sizeVariance = 15.0f;
            p.lifeBase = 10.0f;
            p.lifeVariance = 3.0f;
            p.speedBase = 30.0f;
            p.speedVariance = 15.0f;
            p.rotationSpeed = 4.0f;
            p.turbulenceFactor = 1.0f;
            p.textureIndex = TEX_PAPER_BASE;
            break;
        case ParticleType::Spark:
            p.gravity = 1200.0f;
            p.drag = 0.005f;
            p.windFactor = 0.5f;
            p.sizeBase = 8.0f;
            p.sizeVariance = 3.0f;
            p.lifeBase = 2.0f;
            p.lifeVariance = 1.0f;
            p.speedBase = 150.0f;
            p.speedVariance = 80.0f;
            p.glowIntensity = 1.0f;
            p.buoyancy = -1.0f;
            p.textureIndex = TEX_SPARK_BASE;
            break;
        case ParticleType::Firefly:
            p.gravity = 0.0f;     // mass=0: 无重力漂浮
            p.drag = 0.010f;
            p.windFactor = 0.3f;
            p.sizeBase = 50.0f;
            p.sizeVariance = 16.0f;
            p.lifeBase = 30.0f;
            p.lifeVariance = 10.0f;
            p.speedBase = 15.0f;
            p.speedVariance = 10.0f;
            p.rotationSpeed = 0.0f;
            p.glowIntensity = 1.0f;
            p.turbulenceFactor = 2.0f;
            p.textureIndex = TEX_FLY_BASE;
            break;
        case ParticleType::Snow:
            p.gravity = 150.0f;
            p.drag = 0.025f;
            p.windFactor = 1.5f;
            p.sizeBase = 16.0f;
            p.sizeVariance = 8.0f;
            p.lifeBase = 15.0f;
            p.lifeVariance = 5.0f;
            p.speedBase = 10.0f;
            p.speedVariance = 5.0f;
            p.rotationSpeed = 1.0f;
            p.turbulenceFactor = 1.2f;
            p.textureIndex = TEX_SNOW_BASE;
            break;
        case ParticleType::Rain:
            p.gravity = 800.0f;
            p.drag = 0.003f;
            p.windFactor = 0.5f;
            p.sizeBase = 18.0f;
            p.sizeVariance = 5.0f;
            p.lifeBase = 4.0f;
            p.lifeVariance = 1.5f;
            p.speedBase = 80.0f;
            p.speedVariance = 30.0f;
            p.rotationSpeed = 0.0f;
            p.turbulenceFactor = 0.2f;
            p.textureIndex = TEX_RAIN_BASE;
            break;
        case ParticleType::Hail:
            p.gravity = 3000.0f;
            p.drag = 0.0015f;
            p.windFactor = 0.3f;
            p.sizeBase = 8.0f;
            p.sizeVariance = 3.0f;
            p.lifeBase = 4.0f;
            p.lifeVariance = 1.0f;
            p.speedBase = 80.0f;
            p.speedVariance = 40.0f;
            p.bounceFactor = 0.5f;
            p.textureIndex = TEX_HAIL_BASE;
            break;
        case ParticleType::Lightning:
            p.gravity = 0.0f;
            p.drag = 0.0f;
            p.windFactor = 0.0f;
            p.sizeBase = 30.0f;
            p.sizeVariance = 10.0f;
            p.lifeBase = 0.3f;
            p.lifeVariance = 0.1f;
            p.speedBase = 0.0f;
            p.rotationSpeed = 0.0f;
            p.glowIntensity = 2.0f;
            p.textureIndex = TEX_LIGHT_BASE;
            break;
        case ParticleType::Fire:
            p.gravity = -800.0f;  // 负值=上升
            p.drag = 0.010f;
            p.windFactor = 1.0f;
            p.sizeBase = 25.0f;
            p.sizeVariance = 12.0f;
            p.lifeBase = 3.0f;
            p.lifeVariance = 1.5f;
            p.speedBase = 40.0f;
            p.speedVariance = 20.0f;
            p.buoyancy = 3.0f;
            p.rotationSpeed = 5.0f;
            p.turbulenceFactor = 2.5f;
            p.glowIntensity = 0.8f;
            p.textureIndex = TEX_FIRE_BASE;
            break;
        case ParticleType::Steam:
            p.gravity = -300.0f;
            p.drag = 0.015f;
            p.windFactor = 1.5f;
            p.sizeBase = 40.0f;
            p.sizeVariance = 15.0f;
            p.lifeBase = 6.0f;
            p.lifeVariance = 2.0f;
            p.speedBase = 20.0f;
            p.speedVariance = 10.0f;
            p.buoyancy = 2.0f;
            p.rotationSpeed = 0.5f;
            p.turbulenceFactor = 2.0f;
            p.textureIndex = TEX_STEAM_BASE;
            break;
        case ParticleType::Smoke:
            p.gravity = -150.0f;
            p.drag = 0.020f;
            p.windFactor = 2.0f;
            p.sizeBase = 35.0f;
            p.sizeVariance = 12.0f;
            p.lifeBase = 10.0f;
            p.lifeVariance = 3.0f;
            p.speedBase = 15.0f;
            p.speedVariance = 8.0f;
            p.buoyancy = 1.5f;
            p.rotationSpeed = 0.3f;
            p.turbulenceFactor = 1.5f;
            p.textureIndex = TEX_SMOKE_BASE;
            break;
        case ParticleType::Firework:
            p.gravity = 1200.0f;
            p.drag = 0.005f;
            p.windFactor = 0.5f;
            p.sizeBase = 90.0f;
            p.sizeVariance = 30.0f;
            p.lifeBase = 4.0f;
            p.lifeVariance = 1.5f;
            p.speedBase = 120.0f;
            p.speedVariance = 50.0f;
            p.glowIntensity = 1.5f;
            p.rotationSpeed = 0.0f;
            p.textureIndex = TEX_FW_BASE;
            break;
        default:
            break;
    }
    return p;
}

// 类型默认惯性质量 (0=特殊: 无重力, 最大漂浮感)
float getDefaultMass(ParticleType type) {
    switch (type) {
        case ParticleType::Leaf:      return 2.0f;
        case ParticleType::Petal:     return 1.5f;
        case ParticleType::Dandelion: return 0.0f;  // 无重力漂浮
        case ParticleType::Paper:     return 3.0f;
        case ParticleType::Spark:     return 1.25f;
        case ParticleType::Firefly:   return 0.0f;  // 无重力漂浮
        case ParticleType::Snow:      return 2.0f;
        case ParticleType::Rain:      return 10.0f;
        case ParticleType::Hail:      return 15.0f;
        case ParticleType::Lightning: return 1.0f;
        case ParticleType::Fire:      return 0.4f;
        case ParticleType::Steam:     return 0.4f;
        case ParticleType::Smoke:     return 0.4f;
        case ParticleType::Firework:  return 1.0f;
        default: return 1.0f;
    }
}


} // namespace particles
