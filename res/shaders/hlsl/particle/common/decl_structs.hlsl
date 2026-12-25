float newspaperFold(float seed, float seedN, float t, float2 wind, float speed) {
    float ph = frac(seed * 0.013) * 6.2832;
    float ft = t * (0.78 + 0.50 * frac(sin(seed * 0.0617) * 43758.5453));
    float a = pow(max(0.0, sin(ft*0.45 + ph)), 8.0);
    float b = pow(max(0.0, sin(ft*0.23 + ph*2.1)), 6.0) * 0.85;
    float c = pow(max(0.0, sin(ft*0.71 + ph*3.3)), 7.0) * 0.7;
    float drive = max(a, max(b, c)) + 0.12 + 0.55 * saturate(length(wind)/14.0);
    return min(lerp(0.05, 1.50, smoothstep(0.35, 0.80, drive))
               * (0.90 + 0.20 * seedN) * (0.80 + 0.45 * saturate(speed/700.0)), 1.75);
}

// 落叶和花瓣的碰撞、绘制共用卷曲和扭转。
void deformLeaf(inout float3 v, inout float3 n, float2 uv, float shape, float seedN) {
    float aspect = clamp(shape, 0.1, 1.5);
    float curl = 0.5 + seedN * 1.3;
    float t = uv.y * 2.0 - 1.0;
    float bend = t*t * (0.3 + seedN*0.5) * lerp(0.4, 1.0, smoothstep(0.2, 0.8, aspect));
    v.x = v.x * aspect + sin(uv.y*3.14 + seedN*6.28) * 0.05 * (1.0-aspect*0.5);
    v.z = v.z * curl + bend + uv.x * (seedN-0.5) * 0.30;
    if(aspect < 0.35) v.z += sin(uv.y*6.28 + seedN*6.28) * 0.10 * (1.0-aspect/0.35);
    n = normalize(float3(n.xy * curl, n.z + bend*0.3));
}

// ============================================================================
// [hlsl/particle/common/decl_structs.hlsl] 粒子系统核心结构单一真源 (#3113)
//
// struct Particle / struct EmitterGPU 曾在 9+6 份 shader 各自拷贝声明 — 任一处
// 与 CPU 布局漂移 = 静默数据错位(渲染错乱无报错)。本文件为唯一声明源, 全部
// 消费方统一 #include 引用(shaderMgr 文本展开+依赖追踪: 本文件变化 → 所有
// 引用方自动重编):
//     #include "hlsl/particle/common/decl_structs.hlsl"
//
// CPU 侧布局权威(双侧同步修改, 缺一即编译失败或 static_assert 失败):
//   Particle   → 粒子池 Pool128 (stride 128B, particle_dx11_bindings.h)
//                + PhysStateGpu p_posSize..p_extra3 (+200..+264B,
//                  static_assert 328B 锁字段序/尺寸)
//   EmitterGPU → uploadEmitterData EmitterGPUData (particle_system_dx11.cpp,
//                14×float4=224B; struct 为函数局部, 无 static_assert — 布局
//                锁定依赖本文件探针 + 头部注释对照)
//
// ── 布局自检: fxc static_assert 等价物 (#3113) ──
// fxc(d3dcompiler_47)不支持 static_assert/sizeof/offsetof → 用"位置初始化器+
// 常量负数组索引"组合实现编译期断言(实测 error X3017/X3504/X3000):
//   ① 成员增删 → 位置初始化器计数失配 → error X3017;
//   ② 成员改名 → 探针引用点未定义标识符 → error X3000;
//   ③ 成员重排/顺序漂移 → 位置值与字段错位 → 负常量索引 → error X3504 越界。
// 探针为 static const 死代码, fxc 编译期折叠后零运行时开销。
// CPU 侧已有 static_assert 锁布局 → 任一侧漂移均变为显式编译失败, 杜绝
// 静默错位。
// ============================================================================
#ifndef FCC_DECL_STRUCTS_HLSL
#define FCC_DECL_STRUCTS_HLSL

struct Particle {
    float4 posSize;    // xyz=位置 w=尺寸
    float4 velLife;    // xyz=速度 w=寿命(<=0=死)
    float4 rotation;   // x=roll y=pitch z=initLife(orphan待回收标记>0) w=yaw
    float4 angVel;     // x=角速度 y=seed z=shapeParam w=spin
    float4 typeColor;  // x=类型 y=texIdx z=hue w=lightness
    float4 extra;      // x=alpha(渲染vColor.a) y=发射器槽位idx z/w=自定义
    float4 extra2;     // 扩展自定义状态槽1 (extra2.x=浮态标记 w=落水时刻戳等)
    float4 extra3;     // 扩展自定义状态槽2 (extra3.x=Lua tag)
    // 粒子池 stride = 8×float4 = 128B (96B→128B 尾部追加扩展, 现有24f语义/
    // 顺序不变 — 增删字段必须同步 CPU 侧 Pool128/PhysStateGpu!)
};
// — Particle 布局探针(成员序=posSize,velLife,rotation,angVel,typeColor,extra,
//   extra2,extra3; 漂移→编译失败, 见文件头注) —
static const Particle kParticleLayoutProbe = {
    float4(1, 1, 1, 1), float4(2, 2, 2, 2), float4(3, 3, 3, 3), float4(4, 4, 4, 4),
    float4(5, 5, 5, 5), float4(6, 6, 6, 6), float4(7, 7, 7, 7), float4(8, 8, 8, 8)
};
static const float kParticleLayoutChkArr[1] = { 0.0 };
static const float kParticleLayoutChk = kParticleLayoutChkArr[
    (kParticleLayoutProbe.posSize.x == 1.0 && kParticleLayoutProbe.velLife.x == 2.0 &&
     kParticleLayoutProbe.rotation.x == 3.0 && kParticleLayoutProbe.angVel.x == 4.0 &&
     kParticleLayoutProbe.typeColor.x == 5.0 && kParticleLayoutProbe.extra.x == 6.0 &&
     kParticleLayoutProbe.extra2.x == 7.0 && kParticleLayoutProbe.extra3.x == 8.0) ? 0 : -1];

// per-emitter 参数块 — 布局与 uploadEmitterData EmitterGPUData 严格一致
// (particle_system_dx11.cpp: 14×float4=224B; 勿加占位成员!)
// windEnv 是第9个vec4 → 逐emitter寻址步进224B, 不能当作紧凑vec4数组步进16B!
// velParams.y=vfxB(发光), .z=vfxC(鼠标吸引), .w=vfxA(翅膀频率);
// lightParams/anisoParams/normalWind = per-emitter光照/各向异性/法线+风系数;
// viewParams: x=视角(0俯~0.5平~1仰), y=水面鱼标志, z=水面线y, w=特写静态。
struct EmitterGPU {
    float4 posShape, sizeDir, velParams, typeParams, lifeParams, emitParams,
           extraParams, dirCone, windEnv, lightParams, anisoParams, normalWind,
           emitShift, viewParams;
};
// — EmitterGPU 布局探针(14成员序锁定; 漂移→编译失败, 见文件头注) —
static const EmitterGPU kEmitterLayoutProbe = {
    float4(1, 1, 1, 1),  float4(2, 2, 2, 2),  float4(3, 3, 3, 3),  float4(4, 4, 4, 4),
    float4(5, 5, 5, 5),  float4(6, 6, 6, 6),  float4(7, 7, 7, 7),  float4(8, 8, 8, 8),
    float4(9, 9, 9, 9),  float4(10, 10, 10, 10), float4(11, 11, 11, 11),
    float4(12, 12, 12, 12), float4(13, 13, 13, 13), float4(14, 14, 14, 14)
};
static const float kEmitterLayoutChkArr[1] = { 0.0 };
static const float kEmitterLayoutChk = kEmitterLayoutChkArr[
    (kEmitterLayoutProbe.posShape.x == 1.0 && kEmitterLayoutProbe.sizeDir.x == 2.0 &&
     kEmitterLayoutProbe.velParams.x == 3.0 && kEmitterLayoutProbe.typeParams.x == 4.0 &&
     kEmitterLayoutProbe.lifeParams.x == 5.0 && kEmitterLayoutProbe.emitParams.x == 6.0 &&
     kEmitterLayoutProbe.extraParams.x == 7.0 && kEmitterLayoutProbe.dirCone.x == 8.0 &&
     kEmitterLayoutProbe.windEnv.x == 9.0 && kEmitterLayoutProbe.lightParams.x == 10.0 &&
     kEmitterLayoutProbe.anisoParams.x == 11.0 && kEmitterLayoutProbe.normalWind.x == 12.0 &&
     kEmitterLayoutProbe.emitShift.x == 13.0 && kEmitterLayoutProbe.viewParams.x == 14.0)
    ? 0 : -1];

#endif // FCC_DECL_STRUCTS_HLSL
