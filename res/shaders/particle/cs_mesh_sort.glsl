#version 430 core
layout(local_size_x = 256) in;
struct Particle { vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor; vec4 extra; vec4 extra2; vec4 extra3; }; // #1940: extra2/extra3=扩展自定义状态槽(96B→128B)
layout(std430, binding=0) buffer ParticleBuffer { Particle particles[]; };
layout(std430, binding=6) buffer MeshDrawIndices { uint meshIdx[]; };
// #1909: 家族A(叶/瓣/蒲/纸/鸟/雹/昆虫/动态非鱼)排序键=环绕相机旋转后渲染深度
// (风主#8778: 以场景中心为旋转中心、中心到相机距离cameraDist为半径旋转相机
// 位置, 镜头恒朝向中心 ≡ 世界绕中心刚体Rx(camPitchAng)而相机不动 — 严格等价,
// 见vs_particle_mesh视角块证明; vs已按此旋转pos) → 排序键必须与VS同键,
// 否则非默认视角下层序错乱(交叠粒子闪烁)。结构与uploadEmitterData严格一致。
struct EmitterGPU { vec4 posShape, sizeDir, velParams, typeParams, lifeParams, emitParams, extraParams, dirCone, windEnv, lightParams, anisoParams, normalWind, emitShift, viewParams; };
layout(std430, binding=3) buffer EmitterSortBuffer { EmitterGPU emitters[]; };
uniform int uEmitterWindCount;
uniform float uViewAngle; // 回退: 无归属粒子 (特写/benchmark)
// #1873R3: 行为域别名表 — 家族A门控(动态类型按行为域归类, 与VS同源)
uniform uint uBehaviorAlias[64];
uniform int uCount;      // 排序范围 (2的幂, 含哨兵)
uniform int uStage;      // bitonic 阶段 k (外层)
uniform int uPass;       // bitonic 子步 j (内层)
float meshDepthKey(uint ai) {
    vec3 p = particles[ai].posSize.xyz;
    uint tp = uint(particles[ai].typeColor.x);
    uint dom = uBehaviorAlias[min(tp, 63u)];
    // #1909(风主#8778): 家族A = 行为域∉{6鱼,7雨,9电,10火,11云,12烟,14水花,15水波}
    // (VS旋转pos=相机旋转; 鱼/体积类VS不旋转pos → 键保持原-z)
    bool famA = !(dom==6u||dom==7u||dom==9u||dom==10u
               || dom==11u||dom==12u||dom==14u||dom==15u);
    // #1909R2b 鱼(域6): 环绕键=Rx(eff)后深度 — eff=θ−锚角, 锚角按类型默认
    // 视图推导(与VS/CS同源): 内置鱼群(原始type=6)默认va=0俯视→锚90° /
    // 动态鱼类别(behavior=6扩展)→锚0° / 特写展台→0; 水面鱼未动滑条(=0.5)
    // 强制t=0。默认eff=0≡-z原键。
    if(dom==6u){
        float t = uViewAngle;
        int emId = int(particles[ai].extra.y);
        float waterF = 0.0, cvwF = 0.0;
        if(emId >= 0 && emId < uEmitterWindCount){
            t = emitters[emId].viewParams.x;
            waterF = emitters[emId].viewParams.y;
            cvwF   = emitters[emId].viewParams.w;
        }
        if(cvwF > 0.5) return -p.z;                          // 特写展台: 附加角0
        if(waterF > 0.5 && abs(t - 0.5) < 0.001) t = 0.0;    // 水面鱼未动滑条=俯视
        t = clamp(t, 0.0, 1.0);
        float cpF = (t < 0.5) ? mix(1.5708, 0.0, t*2.0)
                              : mix(0.0, -1.5708, (t-0.5)*2.0);
        float anchorF = (tp == 6u) ? 1.5708 : 0.0;   // 内置鱼群俯视锚 / 动态鱼平视锚
        float effF = cpF - anchorF;
        return -(p.y*sin(effF) + p.z*cos(effF));
    }
    if(famA){
        // 与vs_particle_mesh视角块同源: per-emitter视角, 无归属回退uViewAngle;
        // 家族A无鱼/特写覆盖(那些仅fishVa分支) → 直接clamp+分段插值
        float t = uViewAngle;
        int emId = int(particles[ai].extra.y);
        if(emId >= 0 && emId < uEmitterWindCount)
            t = emitters[emId].viewParams.x;
        t = clamp(t, 0.0, 1.0);
        float ang = (t < 0.5) ? mix(1.5708, 0.0, t*2.0)
                              : mix(0.0, -1.5708, (t-0.5)*2.0);
        // 渲染深度 = pos经Rx(ang)旋转后的z分量(vs: z2=pos.y*sa+pos.z*ca)
        return -(p.y*sin(ang) + p.z*cos(ang));
    }
    // #1618: t11云雾键=-z-1e6 恒小于其他类型 → 云雾沉到列表最前(最先绘制,在最底层)
    return -p.z - ((tp==11u) ? 1e6 : 0.0);
}
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= uint(uCount)) return;
    uint k = uint(uStage);
    uint j = uint(uPass);
    uint l = i ^ j;
    if (l <= i) return;
    bool ascending = (i & k) == 0u;
    uint ai = meshIdx[i];
    uint al = meshIdx[l];
    // #1837 z-fighting全局根治 — 两层机制:
    // ① band量化: 排序键按16px深度带粗化(floor(k/BAND)) — 物理湍流使粒子z
    //   持续微漂(随机游走), 旧连续键下两片重叠叶子的相对z每帧随机交叉→层序
    //   高频切换=疯狂闪烁。量化后: 深度差<16px的粒子(≈屏幕重叠粒子)锁定同一
    //   band→层序稳定; 真实分离(跨带)仍按深度序正确遮挡。band边界穿越是低频
    //   事件(需漂移16px), 观感=自然遮挡变化而非抖动。
    // ② id决胜: 同band内按槽位id(活粒子帧间恒定)决胜 → (band,id)构成全序 →
    //   bitonic排序输出与compact顺序无关的唯一确定结果 → 同band粒子帧间层序
    //   恒定, 闪烁根除。哨兵(key=1e30)量化后仍沉尾。
    const float BAND = 16.0;
    float ka = (ai == 0xffffffffu) ? 1e30 : meshDepthKey(ai);
    float kl = (al == 0xffffffffu) ? 1e30 : meshDepthKey(al);
    float qa = floor(ka / BAND);
    float ql = floor(kl / BAND);
    bool bFirst = (qa != ql) ? (ql < qa) : (al < ai);
    if (bFirst == ascending) {
        meshIdx[i] = al;
        meshIdx[l] = ai;
    }
}
