#version 430 core
layout(std430, binding=0) readonly buffer ParticleBuffer{ float particleData[]; };
layout(std430, binding=8) readonly buffer BbDrawIndices { uint bbIdx[]; };
vec2 qo[4]=vec2[4](vec2(-0.5,-0.5),vec2(0.5,-0.5),vec2(0.5,0.5),vec2(-0.5,0.5));
vec2 qu[4]=vec2[4](vec2(0,0),vec2(1,0),vec2(1,1),vec2(0,1));
// #7917: 火焰细分网格 — 单列×12行=12单元×6顶点=72顶点 (TRIANGLES), 弧线弯曲逐顶点求值→平滑无折角
// gl_VertexID: 0..71=火焰细分网格(仅type10走此分支), 0..3=普通quad(非火焰类型)
// 反解: cell=vid/6 (cy=cell, cx=0), tri=vid%6 → 角点(u,v): t0=(0,0) t1=(1,0) t2=(0,1) t3=t2 t4=t1 t5=(1,1)
// ⚠ 禁多列: 4列共享边在sway+uvEdge下产生中缝→焰体劈成左右两半 (#7937)
const int FIRE_COLS = 1, FIRE_ROWS = 12, FIRE_VERTS = FIRE_COLS * FIRE_ROWS * 6;
uniform vec2 uScreenSize;
uniform int uSkipMeshTypes;
uniform float uTime;
uniform float uFwTrail; // 烟花曳尾长度 (vfxB)
uniform vec2 uEnvWind; // 火焰 VS 顶点风偏剪切 (全局兜底: 面板风+微风+声浪)
uniform float uFireWindFactor; // 火焰风感度 0~1 (乘歪斜幅度)
// #1655 per-emitter 面板风: 粒子 extra.y=emitter索引 → 该emitter的风力×风向
// ⚠ 布局与 uploadEmitterData EmitterGPUData 严格一致 (12×vec4=192B):
// windEnv 是第9个vec4 → 步进192B, 不能当作紧凑vec4数组步进16B!
// velParams.y=vfxB(发光), .z=vfxC(鼠标吸引), .w=vfxA(翅膀频率); lightParams/anisoParams/normalWind=#1667
struct EmitterGPU { vec4 posShape, sizeDir, velParams, typeParams, lifeParams, emitParams, extraParams, dirCone, windEnv, lightParams, anisoParams, normalWind; };
layout(std430, binding = 3) readonly buffer EmitterWindBuffer { EmitterGPU emitters[]; };
uniform int uEmitterWindCount;
uniform vec2 uEnvWindExt; // 全局外部风叠加 (微风+声浪, 与面板风分离)
uniform vec4 uTypeVfx[17]; // 雪花蓬松→尺寸等 (含type16昆虫)
uniform float uViewAngle; // 0=俯视 … 0.5=平视 … 1=仰视
out vec2 vUV; out vec4 vColor; flat out int vTexIdx;
out float vLifeRatio; out float vGlow; out float vFlipScale;
out float vBlink;
out float vSeed;
out float vSplash;
flat out uint vType;
flat out int vAtlasColor; // 1=随机模型: 用贴图色, 禁止伪青色哨兵
flat out float vBillRs; // billboard 半宽(像素), 供闪电 3px 热芯
vec3 typeClassicRGB(uint type){
    if(type==4u) return vec3(1.00, 0.28, 0.04); // #1674 火星橙红 (hue18,s0.95,l0.62)
    if(type==5u) return vec3(1.00, 0.55, 0.06); // #1674 萤火虫橙黄 (hue45,s0.95,l0.72)
    if(type==6u) return vec3(0.96, 0.97, 0.98); // 雪白
    if(type==7u) return vec3(0.90, 0.92, 0.94); // 近无色水
    if(type==8u) return vec3(0.93, 0.94, 0.95);
    if(type==9u) return vec3(1.00, 0.97, 0.88); // 暖白电
    if(type==10u) return vec3(1.00, 0.42, 0.06); // 火橙
    if(type==11u) return vec3(0.96, 0.98, 1.00); // 洁白汽 (非脏灰)
    if(type==12u) return vec3(0.22, 0.20, 0.18); // 暖灰烟
    if(type==13u) return vec3(1.00, 0.82, 0.35); // 烟花 (随机时由 emit 烘焙每发独立色)
    if(type==14u) return vec3(0.22, 0.42, 0.58); // 水花青玻璃
    if(type==15u) return vec3(0.18, 0.38, 0.54); // 水波青玻璃
    if(type==0u) return vec3(0.35, 0.55, 0.12);
    if(type==1u) return vec3(0.95, 0.45, 0.55);
    return vec3(1.0);
}
void main(){
    // GPU-driven: 实例→压缩后的活粒子索引 (compact CS 每帧生成)
    int vi=gl_VertexID;
    int pi=int(bbIdx[gl_InstanceID]);
    // v58: bitonic排序填充槽哨兵=0xffffffff → 剔除 (防particleData越界读)
    if(pi==int(0xffffffff)){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vType=99u;vAtlasColor=0;vBillRs=1.0;return;
    }
    int base=pi*24;
    vec3 pos=vec3(particleData[base+0],particleData[base+1],particleData[base+2]);
    // 视角: 绕 X 旋转 Y/Z — 俯视把高度压进景深, 仰视抬升画面高度感
    {
        float t=clamp(uViewAngle,0.0,1.0);
        float pitchCam=(t<0.5)?mix(1.10,0.0,t*2.0):mix(0.0,-0.50,(t-0.5)*2.0);
        float ca=cos(pitchCam), sa=sin(pitchCam);
        float y2=pos.y*ca - pos.z*sa;
        float z2=pos.y*sa + pos.z*ca;
        pos=vec3(pos.x, y2, z2);
    }
    float size=particleData[base+3];
    float life=particleData[base+7];
    float roll=particleData[base+8],pitch=particleData[base+9];
    float initLife=particleData[base+10];
    float typeF=particleData[base+16];
    float texIdxF=particleData[base+17];
    float hue=particleData[base+18],lit=particleData[base+19];
    float alpha=particleData[base+20];
    float seed=particleData[base+13];
    vSeed=seed;
    vSplash=particleData[base+23]; // extra.w: rain splash phase

    if(life<=0.0){gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vType=99u;vAtlasColor=0;vBillRs=1.0;return;}
    uint type=uint(typeF);
    vType=type;
    vAtlasColor=0;
    // 烟花零尺寸: 不画
    if(type==13u && size < 0.5){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vBillRs=1.0;return;
    }
    // 禁止billboard: 叶/瓣/纸 + 体积天气 + 昆虫(mesh路径); 雪花6/闪电9/火焰10 走 billboard
    if(type<=3u || (type>=7u && type<=12u && type!=9u && type!=10u) || type==14u || type==15u || type==16u){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vBillRs=1.0;return;
    }
    // additive 仅火星/萤火虫; 闪电/烟花走预乘 (禁 additive 激光/铁丝过曝)
    // 昆虫(type=16)走mesh路径, 不渲染billboard (含Pass 2b additive)
    if(uSkipMeshTypes==2 && !(type==4u||type==5u||type==13u)){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vBillRs=1.0;return;
    }
    if(uSkipMeshTypes!=2 && (type==4u||type==5u||type==13u||type==16u)){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vBillRs=1.0;return;
    }
    // #7917: 火焰细分网格pass (uSkipMeshTypes==3, TRIANGLES 72顶点): 只画type10;
    // 其他pass (mode 0/1/2, FAN 4顶点) 禁画火焰 — 弧线弯曲在4顶点间线性插值会折角
    if(uSkipMeshTypes==3 && type!=10u){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vBillRs=1.0;return;
    }
    if(uSkipMeshTypes!=3 && type==10u){ // [对照2] mode3禁用时mode1仍画火焰
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vBillRs=1.0;return;
    }
    float depthF=1.0+pos.z*0.001;
    float screenScale = uScreenSize.y / 1080.0;
    float rs=max(size,2.0)*depthF*screenScale;
    // 星尘粒子(texIdx=42): 随z变化大小 (近=9px, 远=5px)
    if(type==4u && int(texIdxF)==42){
        float zNorm = clamp(pos.z * 0.001 + 0.5, 0.0, 1.0);
        rs = mix(2.5, 4.5, zNorm);
    }
    // 火焰: 固定画布倍率; 风偏改 VS 顶点剪切 (禁放大空画布→竖直面片/裁切乱模)
    // #1675: 生长因子 — 声明于函数作用域供 t10 块使用 (以根锚为不动点缩放)
    float grow = 1.0;
    if(type==10u){
        rs *= 2.4;
        // #1666: 生长=从小变大 (替代FS透明淡入), 全尺寸在寿内自然消散;
        // 消亡期(后25%)仍由FS密度淡出承担
        // #1674: 生长速度×2 — 窗口 35%寿命→17.5%寿命;
        // 无限寿命(1e5秒)时 life/initLife 恒≈1 → 改用绝对年龄(初始寿命-剩余寿命, 秒):
        //   ageAbs/0.175 即长成 (发射后0.175s达全尺寸)
        // #1675: 喷枪火焰(sv5) 粒子产生从小到大的速度×4 (窗口0.175→0.04375s)
        // grow不乘rs — 在t10块内以根锚(0,-0.5)为不动点缩放rot (禁中心缩放平移喷口)
        float growWin = 0.175;
        if(int(clamp(float(texIdxF) - 101.5, 0.0, 9.0)) == 5) growWin = 0.04375;
        if(initLife >= 1e4){
            float ageAbs = max(initLife - life, 0.0); // initLife恒=1e5, ageAbs=已存活秒数
            grow = mix(0.15, 1.0, smoothstep(0.0, growWin, ageAbs));
        } else {
            float ageN = clamp(1.0 - life / max(initLife, 1e-3), 0.0, 1.0);
            grow = mix(0.15, 1.0, smoothstep(0.0, growWin, ageN));
        }
    }
    if(type==11u||type==12u) rs *= 2.35;
    // 闪电段: 可见粗细 (大小由 CS boltScale 决定)
    if(type==9u) rs *= 1.05;
    if(type==6u){
        // 雪花 billboard: size = 1080p 下半宽像素 (与 UI「大小」1:1)
        // 蓬松度轻微改尺寸 — 与旧 mesh 路径 sizeMul 一致; 禁止额外 1.85 放大
        float fluff=clamp(uTypeVfx[6].x,0.0,1.5);
        rs *= mix(0.85,1.25,fluff/1.5);
    }
    if(type==8u) rs *= 1.55;
    if(type==7u && vSplash > 0.5) rs *= 2.4;
    if(type==14u) rs *= 0.69; // 原 2.3, 减小70%
    if(type==15u) rs *= 2.6;
    float flipSY=max(abs(cos(pitch)),0.05);
    float flipS=cos(pitch);
    // #7917: 火焰细分网格顶点反解 — 必须 type==10u 且 vid<FIRE_VERTS
    // (非火焰类型粒子 vid=0..3, 禁误入网格分支)
    vec2 off; vec2 uvq;
    if(type==10u && gl_VertexID < FIRE_VERTS){
        int fsvMesh = int(clamp(texIdxF - 101.5, 0.0, 9.0));
        // #7939: sv4烛火/sv5喷枪 — 6顶点单quad (禁72行网格在尖端行边界产生双尖)
        if(fsvMesh==4 || fsvMesh==5){
            if(gl_VertexID >= 6){
                gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vBillRs=1.0;return;
            }
            vec2 qoF[6]=vec2[6](vec2(-0.5,-0.5),vec2(0.5,-0.5),vec2(0.5,0.5),vec2(-0.5,-0.5),vec2(0.5,0.5),vec2(-0.5,0.5));
            vec2 quF[6]=vec2[6](vec2(0,0),vec2(1,0),vec2(1,1),vec2(0,0),vec2(1,1),vec2(0,1));
            off = qoF[gl_VertexID];
            uvq = quF[gl_VertexID];
        } else {
        int vid = gl_VertexID;
        int cell = vid / 6;                 // 0..47
        int tri  = vid % 6;                 // 0..5
        // 单元内角点(u,v): t0=(0,0) t1=(1,0) t2=(0,1) t3=(0,1) t4=(1,0) t5=(1,1)
        // ⚠ t4=(1,0)! v按行: t2/t3/t5在v=1行, t0/t1/t4在v=0行 (旧 (tri>=2) 对t4错算v=1
        //  → 上三角(t3,t4,t5)中t4与t5重合退化成线→上三角从未渲染→右半锯齿缺失!)
        int u = (tri==1||tri==4||tri==5) ? 1 : 0;
        int v = (tri==2||tri==3||tri==5) ? 1 : 0;
        // #7917: 网格边界禁重叠 — 相邻三角形共享边由GL填充规则保证不重不漏;
        // 大pad重叠会让同一像素被uv错位的两个三角形叠加(q.x差~0.5)→单元格边界密度/边缘突变=三角形像素风
        // #7917b: 单列×12行 — 消除列边界(火焰宽度沿法线直线, 水平无弯曲, 列细分多余;
        // 4列共享边在sway+uvEdge下产生2px锯齿缝 → 单列仅保留行边界=弧线细分)
        // ⚠ 单列时cell必须直接映射行(cy=cell, cx=0), 禁用4列的cell%4/cell/4分解
        // #7917b: 正确角点表后共享边顶点精确相同, GL fill rule保证无缝 → pad=0
        // (禁pad>0: 重叠区uv错位→单元格边界密度突变=拼块感)
        int colsUse = FIRE_COLS;
        int cx = (colsUse == 1) ? 0 : (cell % FIRE_COLS);
        int cy = (colsUse == 1) ? cell : (cell / FIRE_COLS);
        if(cy >= FIRE_ROWS){
            gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vBillRs=1.0;return;
        }
        float gx = float(cx+u) / float(FIRE_COLS);
        float gy = float(cy+v) / float(FIRE_ROWS);
        float px = gx;
        float py = gy;
        off = vec2(px * 2.0 - 1.0, py * 2.0 - 1.0) * 0.5; // qo域[-0.5,0.5]
        uvq = vec2(gx, gy);
        } // fsvMesh sv4/sv5 else
    } else {
        off = qo[vi];
        uvq = qu[vi];
    }
    float c=cos(roll),s=sin(roll);
    vec2 rot=vec2(off.x*c-off.y*s,off.x*s+off.y*c);
    // 雨滴: 沿速度方向拉长 (UE Niagara 式 streak)
    if(type==7u && vSplash < 0.5){
        vec2 vel2 = vec2(particleData[base+4], particleData[base+5]);
        float vlen = length(vel2);
        if(vlen > 1.0){
            vec2 dir = vel2 / vlen;
            vec2 perp = vec2(-dir.y, dir.x);
            float streak = 2.2 + 3.5 * clamp(vlen / 200.0, 0.0, 1.0);
            rot = off.x * perp * 0.62 + off.y * dir * streak * 0.5;
        }
    }
    if(type==13u){
        // 原版 Points: size 驱动点径; 头部(flair)再 ×1.5
        float phase = vSplash;
        flipSY = 1.0;
        rot = vec2(off.x, off.y);
        float mul = 0.22;
        if(phase < 0.5) mul = 0.24 * 0.6;       // shell 主体×0.6
        else if(phase < 1.5) mul = 0.30 * 0.6;  // flair 主体×0.6
        else if(phase > 2.4) mul = 0.28;        // crackle (含末期 2.6 和盘龙定制 2.5)
        else {
            // 普通拖尾×0.5; 曳尾滑条仍影响点径
            float tw = clamp(uFwTrail, 0.0, 1.5);
            mul = 0.28 * (0.70 + tw * 0.55) * 0.5;
        }
        float szMin = (phase > 1.5 && phase < 2.4) ? 2.5 : 2.5;
        float szPx = max(size * mul * screenScale, szMin);
        rs = clamp(szPx, szMin, 63.0);
    }
    if(type==9u){
        // 正方形画布: 电弧外形 100% 由 FS SDF 决定, 禁拉成长条面片拼接
        rot = vec2(off.x, off.y);
        flipSY = 1.0;
        rs *= 3.2; // 正方形画布容纳整弧, 外形纯 FS
    }
    if(type==10u){
        // 火舌: UV 保持直立; 顶点按 tipW 剪切成平行四边形 (根不动、顶随风)
        // 歪斜幅度 ∝ 环境风 × 风感度 (CS 禁平移, 视觉歪斜全在此)
        rot = vec2(off.x, off.y);
        flipSY = 1.0;
        // === #1675: 喷射方向 = 弧线弯曲变形 (禁刚体旋转!) ===
        // 火焰是流体: 根部(off.y=-0.5)固定在喷口, 初始切线=喷射方向jetVec,
        // 沿焰轴逐渐弯向竖直上浮(浮力) — 尾部上飘, 全程无整体旋转。
        // 弧线解析积分: P(h) = 根锚 + h·jetVec + (up-jetVec)·B(h)
        //   B(h) = h³/(3L²)  (h≤L 弯曲段) | L/3 + (h-L)  (h>L 直上段)
        //   → 根部切线=jetVec 精确, 尾部方向=up 精确, 曲率连续
        // 宽度偏移沿弧线【法线】(垂直切线) — 焰体侧边始终贴合弧线, 无波浪扭曲
        // 切线 T(h) = normalize(jetVec + (up-jetVec)·dB/dh), dB/dh=h²/L²|1
        {
            float jetTheta = particleData[base+15]; // angVel.w = 喷射角θ
            int fsv = int(clamp(texIdxF - 101.5, 0.0, 9.0)); // variant
            float fAx = clamp(uTypeVfx[10].x / 0.9, 0.0, 1.67);
            // 喷射长度: sv5/8 画布沿焰轴拉伸 (根半边固定, 尖半边∝强度延伸)
            float jetLen = 1.0;
            if(fsv==5 || fsv==8){
                jetLen = (fsv==5) ? (1.8 + 2.8*fAx)                    // 喷枪: 更长
                                  : (1.5 + 2.2*fAx) * (0.35 + 0.65*fAx); // 火舌: 力度增益
                float yA = clamp(off.y + 0.5, 0.0, 1.0);  // 0=根 → 1=尖
                off = vec2(off.x, -0.5 + yA * jetLen);      // 根=-0.5恒定
                rot = vec2(off.x, off.y);
            }
            if(abs(jetTheta) > 0.001){
                float ageAbs = max(initLife - life, 0.0);   // 已存活秒数(无限寿命同此式)
                float h = clamp(off.y + 0.5, 0.0, jetLen);  // 距根部焰轴长
                vec2 jetVec = vec2(sin(jetTheta), cos(jetTheta));
                // 弯曲长度 L: #7933 强度→平直度 — 强度>1完全不弯曲(纯直线);
                // 0.9→1.0 平滑过渡 (L×1→50倍jetLen, dB/B≈0=视觉纯直);
                // 低强度→弯曲段短(早飘), 普通焰随时间回正
                float vfxA10 = clamp(uTypeVfx[10].x, 0.0, 1.5);
                float straightK = 1.0 / max(1.0 - smoothstep(0.90, 1.00, vfxA10), 0.02); // 1→50
                float L;
                if(fsv==5)       L = jetLen * mix(0.55, 1.0, clamp(fAx, 0.0, 1.0)) * straightK; // 喷枪
                else if(fsv==8)  L = jetLen * mix(0.15, 0.95, clamp(fAx, 0.0, 1.0)) * straightK; // 火舌: 力度→维持段
                else             L = 0.50 * exp(-ageAbs * 1.2);           // 升腾回正 (τ≈0.83s)
                // 弯曲累积偏移 B(h) 与其导数 dB/dh (切线方向用)
                float B, dB;
                if(h < L){
                    B  = (h*h*h) / max(3.0*L*L, 1e-4);
                    dB = (h*h) / max(L*L, 1e-4);
                } else {
                    B  = L*0.3333 + (h - L);
                    dB = 1.0;
                }
                // 弧线位置(根锚=画布下边中点) 与单位切线
                vec2 P = vec2(0.0, -0.5) + jetVec * h + (vec2(0.0,1.0) - jetVec) * B;
                vec2 T = jetVec + (vec2(0.0,1.0) - jetVec) * dB;
                float tl = length(T);
                T = (tl > 1e-5) ? T / tl : vec2(0.0, 1.0);
                vec2 N = vec2(-T.y, T.x);                  // 弧线法线(左手)
                // 宽度沿法线偏移 (贴合弧线; 生长grow已含在rs, 根锚恒定不平移)
                rot = P + N * off.x;
                // #1675: 焰轴参数传FS — vSplash复用: x=轴向进度h/jetLen(0根→1尖)
                // (FS焰层xd用弧线坐标, 弯曲后中心轴仍准)
                vSplash = clamp(h / max(jetLen, 1e-4), 0.0, 1.0);
            }
        }
        float tipT = clamp((off.y + 1.0) * 0.5, 0.0, 1.0);
        float tipW = tipT * tipT;
        // #1655: 火焰歪斜用所属emitter的面板风 (extra.y), 外部风(微风+声浪)保持全局叠加
        int emId = int(particleData[base+21]);
        vec2 emWind = uEnvWind - uEnvWindExt; // 兜底: 全局风减外部分量=面板风
        if(emId >= 0 && emId < uEmitterWindCount)
            emWind = emitters[emId].windEnv.xy;
        vec2 leanWind = emWind + uEnvWindExt;
        // wind=16 时 tip 侧移约 2.4 半宽 (~50°); 再乘风感度 0~1
        // 顺风倾斜: 9点风(-X)→左偏, 3点风(+X)→右偏 (禁对 X 取反)
        float leanK = 2.4 * clamp(uFireWindFactor, 0.0, 1.0);
        // #1675: 喷枪(sv5)高速射流抗风(风偏×0.25); 喷射火舌(sv8)力度高→抗风
        {
            float fAx2 = clamp(uTypeVfx[10].x / 0.9, 0.0, 1.67);
            if(int(clamp(texIdxF - 101.5, 0.0, 9.0)) == 5) leanK *= 0.25;
            else if(int(clamp(texIdxF - 101.5, 0.0, 9.0)) == 8) leanK *= mix(0.4, 1.0, clamp(fAx2, 0.0, 1.0));
        }
        // 歪斜在旋转后的局部tip上叠加 (先旋转后剪切: 剪切沿旋转后的tip方向)
        float tipT2 = clamp((rot.y + 1.0) * 0.5, 0.0, 1.0);
        float tipW2 = tipT2 * tipT2;
        rot.x += (leanWind.x / 16.0) * leanK * tipW2;
        rot.y += (leanWind.y / 16.0) * leanK * tipW2;
        // === #1675: 生长以根锚(0,-0.5)为不动点 — 禁画布中心缩放导致喷口平移 ===
        // grow<1时整条焰体向根锚收缩, 喷口位置恒定; 尾部从喷口长出 (非横向平移)
        // #7937: sv4烛火/sv5喷枪 寿命末1/4从尖端向根部几何收缩 — 单尖淡出禁左右分裂
        float lifeR = life / max(initLife, 0.001);
        float deathK = 1.0;
        int fsvGrow = int(clamp(texIdxF - 101.5, 0.0, 9.0));
        if((fsvGrow == 4 || fsvGrow == 5) && initLife < 1e4)
            deathK = clamp(lifeR / 0.25, 0.06, 1.0);
        rot = vec2(0.0, -0.5) + (rot - vec2(0.0, -0.5)) * grow * deathK;
    }
    vec2 po=rot*vec2(rs,rs*flipSY);
    vec2 ndc=(pos.xy+po)/(uScreenSize*0.5);
    float depthNDC=clamp(pos.z*0.0005,0.0,0.99);
    gl_Position=vec4(ndc,depthNDC*2.0-1.0,1.0);
    vBillRs = max(rs, 1.0);
    vUV = (type==10u && gl_VertexID < FIRE_VERTS) ? uvq : qu[vi];
    vLifeRatio=life/max(initLife,0.001); vFlipScale=flipS;
    if(hue < 0.0){
        // 随机模型: 经典色 + 标记用贴图色 (绝不用 (-1,1,1) 伪青蓝!)
        // 烟花随机色已在 Emit 按 fireworks-master 烘焙进 typeColor (正 hue), 不应再走此分支
        vAtlasColor = 1;
        vColor = vec4(typeClassicRGB(type), alpha);
    } else {
    float satOverride = fract(hue);
    float hueInt = floor(hue);
    hue = hueInt;
    float sat=0.8;
    if(type==0u)sat=0.7; else if(type==1u)sat=0.8; else if(type==2u)sat=0.22;
    else if(type==3u)sat=0.12; else if(type==4u)sat=0.95; else if(type==5u)sat=0.95;
    else if(type==6u)sat=0.0; else if(type==7u)sat=0.04; else if(type==8u)sat=0.03;
    else if(type==9u)sat=0.85; else if(type==10u)sat=0.95; else if(type==11u)sat=0.04;
    else if(type==12u)sat=0.08; else if(type==13u)sat=0.99;
    if(satOverride > 0.001) sat = satOverride;
    float litUse=lit;
    if((type==11u||type==12u) && sat>0.04) litUse=min(lit, 0.78);
    // 烟花: 银白保留; 彩色完整尊重粒子 H/S/L (非随机自定义主体色)
    if(type==13u){
        bool isSilver = (satOverride < 0.22 && lit > 0.82) || (sat < 0.22 && lit > 0.82);
        if(isSilver){ sat = 0.0; litUse = max(lit, 0.94); }
    }
    float h=hue/360.0;
    float C=(1.0-abs(2.0*litUse-1.0))*sat;
    float X=C*(1.0-abs(mod(h*6.0,2.0)-1.0));
    float M=litUse-C*0.5;
    vec3 rgb;
    if(h<1.0/6.0)rgb=vec3(C,X,0);else if(h<2.0/6.0)rgb=vec3(X,C,0);
    else if(h<3.0/6.0)rgb=vec3(0,C,X);else if(h<4.0/6.0)rgb=vec3(0,X,C);
    else if(h<5.0/6.0)rgb=vec3(X,0,C);else rgb=vec3(C,0,X);
    rgb+=M;
    if(type==13u){
        // 彩色归一保色相; 银白保持近白 RGB (勿 /peak 改变)
        bool isSilver = (max(rgb.r,max(rgb.g,rgb.b)) - min(rgb.r,min(rgb.g,rgb.b))) < 0.12;
        if(!isSilver){
            float peak = max(rgb.r, max(rgb.g, rgb.b));
            if(peak > 1e-4) rgb = rgb / peak;
        } else {
            rgb = vec3(1.0); // 原版 r||1 银星
        }
        vColor = vec4(rgb, alpha);
    } else {
        vColor=vec4(rgb*(1.0+litUse*0.35),alpha);
    }
    }
    vTexIdx=int(texIdxF);
    vGlow=0.0;
    if(type==4u||type==5u)vGlow=1.0;else if(type==9u)vGlow=0.0;
    else if(type==10u)vGlow=0.0;else if(type==13u)vGlow=1.0;
    float blinkFreq = 0.0;
    if(type==4u) blinkFreq=3.0;
    else if(type==5u) blinkFreq=1.5;
    else if(type==9u) blinkFreq=5.5;
    // Fire: 体积噪声自带闪烁, 不再用硬闪
    else if(type==13u) blinkFreq=4.0;
    if(blinkFreq > 0.5) {
        float phase = fract(sin(seed * 0.013) * 43758.5453) * 6.2831853;
        float t = uTime * 6.2831853;
        float blinkRaw = sin(blinkFreq * t + phase) * 0.6 + sin(blinkFreq * 2.7 * t + phase * 1.3) * 0.4;
        vBlink = 0.3 + 0.7 * (0.5 + 0.5 * blinkRaw);
    } else {
        vBlink = 1.0;
    }
}
