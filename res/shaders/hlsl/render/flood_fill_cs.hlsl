// (#2741①) 洪水填充GPU传播 — compute shader scanline span队列算法。
// 单文件单入口(main): CB mode区分三个阶段(编译表entry固定"main"):
//   mode 0 = init: 1线程 — 种子行左右扩展claim+匹配入队首个span, 清state
//   mode 1 = span: 每线程1个span — 邻行(y±1)扫描窗口[x0-1,x1+1]:
//          左外扩claim → 段起点, 向右延伸(可越x1+1继续外扩直到失配/claim失败),
//          match且claim成功的连续段入队写队列(CPU侧ping-pong驱动循环)
//   mode 2 = bbox: 每线程1像素 — vis(或match)∧clip>0 → 原子min/max进state[1]
// 匹配语义与CPU版逐位一致: d²=(p-seed)·(p-seed)四通道 ≤ tol² (整数和float精确)
// 正确性: claim=InterlockedExchange原子防重(跨线程span竞争时像素恰好点亮一次);
// span边界外扩1像素保证邻行水平相邻匹配像素不漏(与CPU scanline等价完备性)。
cbuffer FloodCB : register(b0) {
    float4 fCtrl;    // x=mode(0init/1span/2bbox), y=w, z=h, w=tol2
    float4 fSeed;    // x=seedX, y=seedY, z=qcap(span队列容量), w=bboxMode(0=vis 1=match)
    float4 fSeedCol; // 种子RGBA(0-255), 匹配基准色
    float4 fMisc;    // x=hasClip(bbox门控采样clip), y,z,w=pad
};
Texture2D<float4> srcTex : register(t0);   // 层内容只读副本(匹配采样)
Texture2D clipTex   : register(t1);        // clip强度纹理(可选, bbox门控)
SamplerState pointSamp : register(s0);
RWStructuredBuffer<uint4> state : register(u0);
    // state[0] = { curCount, nextCount, overflow, pad }  span队列计数/溢出
    // state[1] = { minX, minY, maxX, maxY }              填充包围盒(像素)
RWStructuredBuffer<uint> vis : register(u1);       // w*h: 0=未访问 1=已claim
RWStructuredBuffer<uint3> queueR : register(u2);   // 读队列: span(x0, y, x1)
RWStructuredBuffer<uint3> queueW : register(u3);   // 写队列(ping-pong对侧)

bool matchPx(int x, int y) {
    float4 p = srcTex.Load(int3(x, y, 0)) * 255.0;
    float3 d = p.rgb - fSeedCol.rgb;
    float da = p.a - fSeedCol.a;
    return (d.x*d.x + d.y*d.y + d.z*d.z + da*da) <= fCtrl.w;
}
// 原子claim: 未访问→标记已访问, 返回是否首次(竞争失败=别人已处理)
bool claim(int x, int y) {
    uint old = 0;
    InterlockedExchange(vis[y * (int)fCtrl.y + x], 1u, old);
    return old == 0u;
}
void pushSpan(int x0, int y, int x1) {
    uint slot = 0;
    InterlockedAdd(state[0].y, 1u, slot);
    if (slot < (uint)fSeed.z) queueW[slot] = uint3(x0, y, x1);
    else state[0].z = 1u;   // 溢出: 报错标志(CPU侧诊断, 不CPU回退)
}
// span邻行处理: 扫描窗口[segL, x1+1](segL=左外扩端), 段起点限窗口内,
// 段延伸可越过x1+1(右外扩)直到失配/claim失败 — claim竞争切段保证唯一性。
// 左外扩区[segL,x0-1]已被本线程claim(勿重复claim, 必然match)。
void processRow(int x0, int x1, int y) {
    int w = (int)fCtrl.y;
    if (y < 0 || y >= (int)fCtrl.z) return;
    int lx = x0 - 1;
    while (lx >= 0 && matchPx(lx, y) && claim(lx, y)) lx--;
    int segL = lx + 1;   // 左端(无外扩时=x0)
    int x = segL;
    int runStart = -1;
    while (x < w) {
        if (matchPx(x, y)) {
            bool ok;
            if (x < x0) ok = true;                    // 左外扩区已claim
            else if (runStart >= 0) ok = claim(x, y); // 段延伸中(可越窗口)
            else ok = (x <= x1 + 1) && claim(x, y);   // 新段起点限窗口内
            if (ok) {
                if (runStart < 0) runStart = x;
                x++;
                continue;
            }
        }
        if (runStart >= 0) {
            pushSpan(runStart, y, x - 1);
            runStart = -1;
        }
        if (x > x1 + 1) break;   // 已越窗口: 无新段起点, 退出
        x++;
    }
    if (runStart >= 0) pushSpan(runStart, y, x - 1);
}

[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    int w = (int)fCtrl.y, h = (int)fCtrl.z;
    int mode = (int)fCtrl.x;
    if (mode == 0) {
        // init: 单线程(GTid==(0,0)且首组)
        if (gid.x != 0 || gid.y != 0 || gtid.x != 0 || gtid.y != 0) return;
        state[0] = uint4(0u, 0u, 0u, 0u);
        state[1] = uint4(0x7fffffffu, 0x7fffffffu, 0u, 0u);
        int sx = (int)fSeed.x, sy = (int)fSeed.y;
        if (sx < 0 || sx >= w || sy < 0 || sy >= h) return;
        if (!matchPx(sx, sy)) return;   // 种子失配: 空填充
        vis[sy * w + sx] = 1u;
        int lx = sx;
        while (lx > 0 && matchPx(lx - 1, sy) && claim(lx - 1, sy)) lx--;
        int rx = sx;
        while (rx < w - 1 && matchPx(rx + 1, sy) && claim(rx + 1, sy)) rx++;
        pushSpan(lx, sy, rx);
        return;
    }
    if (mode == 1) {
        // span: 线性tid = gid.x*64 + gtid.y*8 + gtid.x, 每线程1 span
        uint cnt = state[0].x;   // 本轮处理数(本轮不改.x, 稳定)
        uint ti = gid.x * 64u + gtid.y * 8u + gtid.x;
        if (ti >= cnt) return;
        uint3 s = queueR[ti];
        processRow((int)s.x, (int)s.z, (int)s.y - 1);
        processRow((int)s.x, (int)s.z, (int)s.y + 1);
        return;
    }
    // bbox: 每线程1像素
    int px = (int)(gid.x * 8u + gtid.x);
    int py = (int)(gid.y * 8u + gtid.y);
    if (px >= w || py >= h) return;
    bool on;
    if (fSeed.w < 0.5f) on = vis[py * w + px] > 0u;
    else on = matchPx(px, py);
    if (!on) return;
    if (fMisc.x > 0.5f) {
        float c = clipTex.SampleLevel(pointSamp,
            float2((px + 0.5f) / fCtrl.y, (py + 0.5f) / fCtrl.z), 0).a;
        if (c < 0.01f) return;   // 与CPU版st<0.01跳过一致
    }
    InterlockedMin(state[1].x, (uint)px);
    InterlockedMin(state[1].y, (uint)py);
    InterlockedMax(state[1].z, (uint)px);
    InterlockedMax(state[1].w, (uint)py);
}
