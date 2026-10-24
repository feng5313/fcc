// cs_skin_pose.hlsl — 单实例骨骼姿态 (拓扑序, 一次线程)
// 关键帧 TRS 驻留缓冲; 本着色器做 slerp/lerp、父乘子、蒙皮矩阵,
// 写入骨纹理供 VS Load。骨纹理动态下标避开 StructuredBuffer 数据依赖索引。
//
// t0 SkinNode  t1 SkinMesh  t2 keys(float4)   u0 boneTex  u1 worlds
cbuffer SkinPoseCB : register(b0) {
    int nodeCount, meshCount, frame0, frameCount;
    float time, fps, duration, _p0;
    int row, doLoop, matrixCount, _p2;
    float4 root0, root1, root2, root3;
};

struct SkinNode {
    int parent;
    int flags;
    float2 pad;
    float4 bindT, bindR, bindS;
    float4 g0, g1, g2, g3;
    float4 i0, i1, i2, i3;
};
struct SkinMesh {
    int node;
    int weighted;
    int2 pad;
    float4 g0, g1, g2, g3;
};

StructuredBuffer<SkinNode> nodes : register(t0);
StructuredBuffer<SkinMesh> meshes : register(t1);
StructuredBuffer<float4> keys : register(t2);
RWTexture2D<float4> boneTex : register(u0);
RWStructuredBuffer<float4> worlds : register(u1);

struct Mat { float4 c0, c1, c2, c3; };

Mat ident() {
    Mat m;
    m.c0 = float4(1, 0, 0, 0);
    m.c1 = float4(0, 1, 0, 0);
    m.c2 = float4(0, 0, 1, 0);
    m.c3 = float4(0, 0, 0, 1);
    return m;
}
Mat mulM(Mat A, Mat B) {
    Mat R;
    R.c0 = A.c0 * B.c0.x + A.c1 * B.c0.y + A.c2 * B.c0.z + A.c3 * B.c0.w;
    R.c1 = A.c0 * B.c1.x + A.c1 * B.c1.y + A.c2 * B.c1.z + A.c3 * B.c1.w;
    R.c2 = A.c0 * B.c2.x + A.c1 * B.c2.y + A.c2 * B.c2.z + A.c3 * B.c2.w;
    R.c3 = A.c0 * B.c3.x + A.c1 * B.c3.y + A.c2 * B.c3.z + A.c3 * B.c3.w;
    return R;
}
Mat from4(float4 a, float4 b, float4 c, float4 d) {
    Mat m; m.c0 = a; m.c1 = b; m.c2 = c; m.c3 = d; return m;
}
Mat quatMat(float4 q) {
    float x = q.x, y = q.y, z = q.z, w = q.w;
    float x2 = x + x, y2 = y + y, z2 = z + z;
    float xx = x * x2, xy = x * y2, xz = x * z2;
    float yy = y * y2, yz = y * z2, zz = z * z2;
    float wx = w * x2, wy = w * y2, wz = w * z2;
    Mat m = ident();
    m.c0 = float4(1.0 - (yy + zz), xy + wz, xz - wy, 0);
    m.c1 = float4(xy - wz, 1.0 - (xx + zz), yz + wx, 0);
    m.c2 = float4(xz + wy, yz - wx, 1.0 - (xx + yy), 0);
    return m;
}
Mat composeTRS(float4 t, float4 q, float4 s) {
    Mat R = quatMat(q);
    R.c0 *= s.x; R.c1 *= s.y; R.c2 *= s.z;
    R.c3 = float4(t.xyz, 1);
    return R;
}
float4 quatNrm(float4 q) {
    float n = length(q);
    return n < 1e-8 ? float4(0, 0, 0, 1) : q / n;
}
float4 quatSlerp(float4 a, float4 b, float t) {
    float cosom = dot(a, b);
    if (cosom < 0) { b = -b; cosom = -cosom; }
    float k0, k1;
    if (cosom > 0.9995) { k0 = 1.0 - t; k1 = t; }
    else {
        float sinom = sqrt(1.0 - cosom * cosom);
        float omega = atan2(sinom, cosom);
        float inv = 1.0 / sinom;
        k0 = sin((1.0 - t) * omega) * inv;
        k1 = sin(t * omega) * inv;
    }
    return quatNrm(a * k0 + b * k1);
}
void storeW(int i, Mat m) {
    int o = i * 4;
    worlds[o] = m.c0; worlds[o + 1] = m.c1;
    worlds[o + 2] = m.c2; worlds[o + 3] = m.c3;
    DeviceMemoryBarrier();
}
Mat loadW(int i) {
    int o = i * 4;
    return from4(worlds[o], worlds[o + 1], worlds[o + 2], worlds[o + 3]);
}
void writeSlot(int slot, Mat m) {
    Mat r = mulM(from4(root0, root1, root2, root3), m);
    boneTex[int2(slot * 4 + 0, row)] = r.c0;
    boneTex[int2(slot * 4 + 1, row)] = r.c1;
    boneTex[int2(slot * 4 + 2, row)] = r.c2;
    boneTex[int2(slot * 4 + 3, row)] = r.c3;
}
Mat nodeSkin(int i, Mat world) {
    SkinNode n = nodes[i];
    if ((n.flags & 1) != 0) return mulM(world, from4(n.g0, n.g1, n.g2, n.g3));
    if ((n.flags & 2) != 0) return mulM(world, from4(n.i0, n.i1, n.i2, n.i3));
    return ident();
}

[numthreads(1, 1, 1)]
void CSMain() {
    if (nodeCount <= 0 || row < 0) return;
    float t = time;
    if (duration > 1e-6) {
        if (doLoop != 0) t = t - duration * floor(t / duration);
        else t = clamp(t, 0.0, duration);
    } else t = 0;
    int i0 = 0, i1 = 0;
    float a = 0;
    if (frameCount > 1 && fps > 0) {
        float ft = clamp(t * fps, 0.0, (float)(frameCount - 1));
        i0 = (int)ft;
        i1 = min(i0 + 1, frameCount - 1);
        a = ft - (float)i0;
    }
    int base0 = (frame0 + i0) * nodeCount;
    int base1 = (frame0 + i1) * nodeCount;
    [loop]
    for (int i = 0; i < nodeCount; i++) {
        SkinNode n = nodes[i];
        float4 tT = n.bindT, q = n.bindR, s = n.bindS;
        if (frameCount > 0) {
            int k0 = (base0 + i) * 3;
            int k1 = (base1 + i) * 3;
            float4 tA = keys[k0], tB = keys[k1];
            float4 qA = keys[k0 + 1], qB = keys[k1 + 1];
            float4 sA = keys[k0 + 2], sB = keys[k1 + 2];
            tT = lerp(tA, tB, a);
            q = quatSlerp(qA, qB, a);
            s = lerp(sA, sB, a);
        }
        Mat local = composeTRS(tT, q, s);
        Mat world = local;
        if (n.parent >= 0) world = mulM(loadW(n.parent), local);
        storeW(i, world);
        writeSlot(i, nodeSkin(i, world));
    }
    [loop]
    for (int m = 0; m < meshCount; m++) {
        SkinMesh sm = meshes[m];
        Mat rigid = ident();
        if (sm.weighted == 0) {
            Mat vert = ident();
            if (sm.node >= 0 && sm.node < nodeCount)
                vert = nodeSkin(sm.node, loadW(sm.node));
            rigid = mulM(vert, from4(sm.g0, sm.g1, sm.g2, sm.g3));
        }
        writeSlot(nodeCount + m, rigid);
    }
}
