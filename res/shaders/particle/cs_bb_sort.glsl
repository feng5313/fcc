#version 430 core
layout(local_size_x = 256) in;
struct Particle { vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor; vec4 extra; };
layout(std430, binding=0) readonly buffer ParticleBuffer { Particle particles[]; };
layout(std430, binding=8) buffer BbDrawIndices { uint bbIdx[]; };
uniform int uCount;
uniform int uStage;
uniform int uPass;
uniform float uViewAngle; // 与 billboard VS 相同的视角俯仰
float bbDepth(uint ai) {
    vec3 p = particles[ai].posSize.xyz;
    float t = clamp(uViewAngle, 0.0, 1.0);
    float pitchCam = (t < 0.5) ? mix(1.10, 0.0, t*2.0) : mix(0.0, -0.50, (t-0.5)*2.0);
    return -(p.y * sin(pitchCam) + p.z * cos(pitchCam));  // 负z2升序=z2降序=远→近
}
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= uint(uCount)) return;
    uint k = uint(uStage);
    uint j = uint(uPass);
    uint l = i ^ j;
    if (l <= i) return;
    bool ascending = (i & k) == 0u;
    uint ai = bbIdx[i];
    uint al = bbIdx[l];
    float ka = (ai == 0xffffffffu) ? 1e30 : bbDepth(ai);
    float kl = (al == 0xffffffffu) ? 1e30 : bbDepth(al);
    if ((ka > kl) == ascending) {
        bbIdx[i] = al;
        bbIdx[l] = ai;
    }
}
