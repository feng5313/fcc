#version 430 core
layout(local_size_x = 256) in;
layout(std430, binding=6) buffer MeshDrawIndices { uint meshIdx[]; };
layout(std430, binding=8) buffer BbDrawIndices { uint bbIdx[]; };
layout(std430, binding=7) readonly buffer AliveCounter { uint meshAlive; uint bbAlive; uint hailAlive; };
uniform int uPadded;   // 2的幂排序范围
uniform int uMode;     // 0=填meshIdx, 1=填bbIdx
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= uint(uPadded)) return;
    if (uMode == 0) {
        if (i >= meshAlive) meshIdx[i] = 0xffffffffu;
    } else {
        if (i >= bbAlive) bbIdx[i] = 0xffffffffu;
    }
}
