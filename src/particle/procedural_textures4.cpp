// ============================================================================
// procedural_textures4.cpp — 参数化粒子贴图变体生成器
// 为14种粒子类型各生成10种完全不同的程序化贴图
// ============================================================================
#include "procedural_textures.h"
#include "noise_engine.h"
#include <cmath>
#include <algorithm>

namespace ptex {

static Texture makeTex(int w, int h) {
    Texture t; t.width = w; t.height = h;
    t.data.resize((size_t)w * h * 4, 0);
    return t;
}

// ============================================================================
// 火星贴图变体 — 10种不同形态
// ============================================================================
Texture generateSparkVariant(int variant, uint32_t seed) {
    int sz = 64;
    switch (variant) {
        case 1: case 6: sz = 48; break;
        case 3: case 8: sz = 80; break;
    }
    Texture t = makeTex(sz, sz);
    float cx = sz * 0.5f, cy = sz * 0.5f;
    PerlinNoise2D perlin(seed + variant * 13);

    for (int y = 0; y < sz; y++) {
        for (int x = 0; x < sz; x++) {
            float dx = x - cx, dy = y - cy;
            float r = sqrtf(dx*dx + dy*dy);
            float alpha = 0, R = 255, G = 220, B = 80;

            switch (variant) {
                case 0: // 球形光点
                    alpha = std::max(clamp01(1.0f - r/5.0f), powf(clamp01(1.0f-r/28.0f),1.5f)*0.8f);
                    break;
                case 1: // 星形(4角)
                    { float a = atan2f(dy,dx); float arms = fabsf(cosf(a*2.0f));
                    alpha = std::max(clamp01(1.0f-r/4.0f), clamp01(1.0f-r/(22.0f*arms+5.0f))*0.7f); }
                    break;
                case 2: // 十字光芒
                    { float ax = fabsf(dx), ay = fabsf(dy);
                    alpha = std::max(clamp01(1.0f-r/4.0f),
                          std::max(clamp01(1.0f-ax/25.0f)*clamp01(1.0f-ay/3.0f),
                                   clamp01(1.0f-ay/25.0f)*clamp01(1.0f-ax/3.0f))*0.8f); }
                    break;
                case 3: // 螺旋碎屑
                    { float a = atan2f(dy,dx); float spiral = sinf(a*4.0f + r*0.3f);
                    alpha = std::max(clamp01(1.0f-r/5.0f), clamp01(1.0f-r/35.0f)*(0.5f+spiral*0.5f)*0.7f); }
                    break;
                case 4: // 六角星
                    { float a = atan2f(dy,dx); float arms = fabsf(cosf(a*3.0f));
                    alpha = std::max(clamp01(1.0f-r/4.0f), clamp01(1.0f-r/(20.0f*arms+5.0f))*0.7f); }
                    break;
                case 5: // 双环
                    alpha = std::max(clamp01(1.0f-r/4.0f),
                          clamp01(1.0f-fabsf(r-16.0f)/4.0f)*0.6f);
                    break;
                case 6: // 熔滴(拉长)
                    { dx /= 0.6f; float rr = sqrtf(dx*dx+dy*dy);
                    alpha = std::max(clamp01(1.0f-rr/5.0f), clamp01(1.0f-rr/20.0f)*0.6f);
                    if (dy < -5) alpha *= 0.7f; }
                    break;
                case 7: // 电弧(锯齿)
                    { float jag = sinf(dy*0.5f)*3.0f;
                    float ddx = fabsf(dx + jag); float rr = sqrtf(ddx*ddx+dy*dy*0.3f);
                    alpha = clamp01(1.0f-rr/4.0f) + clamp01(1.0f-rr/15.0f)*0.4f; }
                    R=180; G=200; B=255;
                    break;
                case 8: // 流星(带尾迹)
                    { float trail = clamp01(1.0f - (-dy+5.0f)/30.0f);
                    float coreR = sqrtf(dx*dx + std::max(0.0f,dy+10.0f)*std::max(0.0f,dy+10.0f)*0.1f);
                    alpha = clamp01(1.0f-coreR/4.0f) + clamp01(1.0f-fabsf(dx)/3.0f)*trail*0.6f; }
                    break;
                case 9: // 喷溅(多点)
                    { alpha = clamp01(1.0f-r/4.0f)*0.9f;
                    for (int i=0;i<5;i++){ float sa=perlin.noise(i*7.3f,0)*6.28f; float sd=8+perlin.noise(i*5.1f,1)*12;
                    float sr=sqrtf((dx-cosf(sa)*sd)*(dx-cosf(sa)*sd)+(dy-sinf(sa)*sd)*(dy-sinf(sa)*sd));
                    alpha = std::max(alpha, clamp01(1.0f-sr/3.0f)*0.5f); } }
                    break;
            }
            alpha = clamp01(alpha);
            uint8_t* px = &t.data[(y*sz+x)*4];
            px[0]=(uint8_t)(R); px[1]=(uint8_t)(G);
            px[2]=(uint8_t)(B); px[3]=(uint8_t)(255*alpha);
        }
    }
    return t;
}

// ============================================================================
// 雪花变体 — 10种不同分形结构
// ============================================================================
Texture generateSnowflakeVariant(int variant, uint32_t seed) {
    int sz = 128; Texture t = makeTex(sz, sz);
    PerlinNoise2D perlin(seed + variant * 17);
    float cx = sz*0.5f, cy = sz*0.5f;
    float armLen = sz * 0.32f; // 缩短避免溢出

    auto drawLine = [&](float x0,float y0,float x1,float y1,float th) {
        float dx=x1-x0, dy=y1-y0; float len=sqrtf(dx*dx+dy*dy);
        if(len<0.5f)return; float nx=-dy/len, ny=dx/len;
        int steps=(int)(len*2);
        for(int s=0;s<=steps;s++){float ft=(float)s/steps;
        float px=lerp(x0,x1,ft), py=lerp(y0,y1,ft);
        for(float td=-th;td<=th;td+=0.5f){int ix=(int)(px+nx*td),iy=(int)(py+ny*td);
        if(ix>=0&&ix<sz&&iy>=0&&iy<sz){float a=clamp01(1.0f-td*td/(th*th));
        uint8_t*p=&t.data[(iy*sz+ix)*4];p[0]=(uint8_t)std::max((float)p[0],245*a);
        p[1]=(uint8_t)std::max((float)p[1],247*a);p[2]=(uint8_t)std::max((float)p[2],250*a);
        p[3]=(uint8_t)std::max((float)p[3],255*a);}}}
    };
    // branch从中心出发, 不回缩到中心
    auto branch=[&](float x,float y,float ang,float len,int depth,float th,auto& self)->void{
        if(depth<=0||len<1)return;
        float x1=x+cosf(ang)*len, y1=y+sinf(ang)*len;
        drawLine(x,y,x1,y1,th);
        float bl=len*0.4f, ba=1.047f;
        // 分支从当前段中间偏后位置发出
        float mx=x1*0.6f+x*0.4f, my=y1*0.6f+y*0.4f;
        self(mx,my,ang-ba,bl,depth-1,th*0.7f,self);
        self(mx,my,ang+ba,bl,depth-1,th*0.7f,self);
        self(x1,y1,ang,len*0.5f,depth-1,th*0.8f,self);
    };

    int arms = 6, depth = 4; float thick = 2.0f;
    switch(variant){
        case 0: arms=6;depth=4;thick=2.0f;break;  // 标准六角
        case 1: arms=6;depth=3;thick=3.5f;break;  // 粗壮板状
        case 2: arms=12;depth=3;thick=1.5f;break; // 十二角
        case 3: arms=3;depth=5;thick=2.0f;break;  // 三角(罕见)
        case 4: arms=6;depth=5;thick=1.0f;break;  // 精细枝状
        case 5: arms=6;depth=2;thick=4.0f;break;  // 简洁柱状
        case 6: arms=8;depth=4;thick=1.8f;break;  // 八角
        case 7: arms=6;depth=3;thick=2.5f;break;  // 扇形偏移
        case 8: arms=6;depth=4;thick=1.5f;break;  // 螺旋臂
        case 9: arms=6;depth=5;thick=2.2f;break;  // 复杂密枝
    }
    for(int i=0;i<arms;i++){
        float a=(float)i/arms*6.28318f-1.5708f;
        if(variant==8) a += perlin.noise(i*0.3f,0)*0.3f; // 螺旋偏移
        branch(cx,cy,a,armLen,depth,thick,branch);
    }
    // 中心光晕
    for(int y=0;y<sz;y++)for(int x=0;x<sz;x++){
        float dx=x-cx,dy=y-cy,r=sqrtf(dx*dx+dy*dy);
        if(r<armLen*0.12f){float g=clamp01(1.0f-r/(armLen*0.12f));
        uint8_t*p=&t.data[(y*sz+x)*4];p[0]=(uint8_t)std::max((float)p[0],248*g);
        p[1]=(uint8_t)std::max((float)p[1],248*g);p[2]=(uint8_t)std::max((float)p[2],250*g);
        p[3]=(uint8_t)std::max((float)p[3],255*g);}
    }
    return t;
}

// ============================================================================
// 雨滴变体 — 10种不同形态
// ============================================================================
Texture generateRainVariant(int variant, uint32_t seed) {
    // 雨滴=细长泪滴/条纹: 上圆下尖, 无弧形无气泡
    int w, h;
    switch(variant){
        case 0: w=24;h=72;break;   // 标准泪滴
        case 1: w=16;h=90;break;   // 细长暴雨
        case 2: w=20;h=60;break;   // 中等
        case 3: w=12;h=100;break;  // 超细暴雨
        case 4: w=28;h=56;break;   // 粗大滴
        case 5: w=22;h=80;break;   // 双尾
        case 6: w=18;h=65;break;   // 中等变体
        case 7: w=14;h=95;break;   // 细长变体
        case 8: w=26;h=52;break;   // 宽短
        case 9: w=20;h=85;break;   // 长条
    }
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(seed+variant*19);
    for(int y=0;y<h;y++)for(int x=0;x<w;x++){
        float dx=(x-w*0.5f)/(w*0.5f);
        float dy=(y-h*0.5f)/(h*0.5f);
        float alpha=0, R=230,G=235,B=240;
        // 所有变体都是泪滴形: 上部圆润, 下部收尖
        float tipFactor = 1.0f; // 1=圆润, >1=更尖
        float widthFactor = 0.7f; // 宽度收窄
        switch(variant){
            case 0: tipFactor=1.2f; widthFactor=0.7f; break; // 标准
            case 1: tipFactor=1.5f; widthFactor=0.5f; break; // 细长
            case 2: tipFactor=1.0f; widthFactor=0.8f; break; // 中等
            case 3: tipFactor=1.8f; widthFactor=0.4f; break; // 超细
            case 4: tipFactor=1.0f; widthFactor=1.0f; break; // 粗大
            case 5: tipFactor=1.3f; widthFactor=0.6f; break; // 双尾
            case 6: tipFactor=1.1f; widthFactor=0.75f;break; // 中等变体
            case 7: tipFactor=1.6f; widthFactor=0.45f;break; // 细长变体
            case 8: tipFactor=0.9f; widthFactor=0.95f;break; // 宽短
            case 9: tipFactor=1.4f; widthFactor=0.55f;break; // 长条
        }
        // 泪滴: 下半部(dy<0)收尖
        float nar;
        if(dy<0.0f){
            nar = (1.0f+dy*0.5f) * tipFactor; // 下部收窄
        } else {
            nar = 1.0f; // 上部圆润
        }
        float ax = fabsf(dx) / (widthFactor * std::max(nar, 0.1f));
        float rr = sqrtf(ax*ax + (dy>0 ? dy*dy*1.5f : dy*dy));
        alpha = clamp01(1.0f - rr) * 1.3f;
        // 变体5: 双尾 — 中心有额外亮线
        if(variant==5 && fabsf(dx)<0.2f) alpha=clamp01(alpha+0.3f);
        // 微弱拖尾光
        float trail = perlin.noise(x*0.2f, y*0.1f)*0.1f;
        alpha = clamp01(alpha + trail);
        R=235;G=238;B=242;
        uint8_t*p=&t.data[(y*w+x)*4];
        p[0]=(uint8_t)(R*alpha);p[1]=(uint8_t)(G*alpha);p[2]=(uint8_t)(B*alpha);
        p[3]=(uint8_t)(230*alpha);
    }
    return t;
}

// ============================================================================
// 蒲公英变体 — 10种不同结构
// 蒲公英变体参数
struct DandelionCfg {
    const char* desc;
    int numFilaments;   // 丝毛数量
    float maxLen;       // 最大丝毛长度 (相对sz)
    float filamentThick;// 丝毛粗细
    float bend;         // 弯曲度
    bool hemisphere;    // 仅上半球辐射(带柄方向为下)
    bool fan;           // 扇形(限制角度范围)
    float fanHalfAngle; // 扇形半角(弧度)
    bool hasStem;       // 是否带柄
    bool hasSeed;       // 中心是否有卵形种子
    float seedSize;     // 种子大小(相对sz)
};

Texture generateDandelionVariant(int variant, uint32_t seed) {
    int sz=128;
    Texture t=makeTex(sz,sz);
    PerlinNoise2D perlin(seed+variant*23);
    PerlinNoise2D perlin2(seed+variant*23+77);
    float cx=sz*0.5f, cy=sz*0.5f;

    // 10种形态定义
    // filamentThick增大: 在128px贴图中需要3~5px半径才有可见覆盖
    static const DandelionCfg cfgs[10] = {
        // 0: 球形中等长度绒毛, 带柄
        {"SphereMed+Stem",  120,0.38f, 3.0f, 0.10f, false, false, 3.14f, true,  false, 0},
        // 1: 半球长绒毛, 带柄
        {"HemiLong+Stem",   100,0.46f, 2.8f, 0.15f, true,  false, 3.14f, true,  false, 0},
        // 2: 盘形稀疏长绒毛, 带柄
        {"DiscSparse+Stem", 65, 0.44f, 3.2f, 0.06f, true,  false, 3.14f, true,  false, 0},
        // 3: 扇形稀疏长绒毛, 中心卵形种子
        {"FanSparse+Seed",  70, 0.42f, 3.0f, 0.05f, true,  true,  1.2f,  false, true,  0.14f},
        // 4: 球形稀疏长绒毛
        {"SphereSparse",    80, 0.44f, 3.2f, 0.08f, false, false, 3.14f, false, false, 0},
        // 5: 团状杂乱绒毛
        {"ClumpMessy",      160,0.34f, 2.5f, 0.30f, false, false, 3.14f, false, false, 0},
        // 6: 中心辐射密绒毛
        {"Dense",           220,0.32f, 2.0f, 0.12f, false, false, 3.14f, false, false, 0},
        // 7: 扇形稀疏长绒毛无种子, 宽扇
        {"FanWide_NoSeed",  60, 0.42f, 2.8f, 0.07f, true,  true,  1.4f,  false, false, 0},
        // 8: 扇形稀疏长绒毛无种子, 中扇
        {"FanMid_NoSeed",   52, 0.42f, 3.0f, 0.05f, true,  true,  0.9f,  false, false, 0},
        // 9: 扇形稀疏长绒毛无种子, 窄扇
        {"FanNarrow_NoSeed",44, 0.42f, 3.2f, 0.04f, true,  true,  0.5f,  false, false, 0},
    };
    const DandelionCfg& cfg = cfgs[variant];
    float maxLen = cfg.maxLen * sz;

    // 绘制柄 (从中心向下)
    if(cfg.hasStem){
        float stemLen = sz * 0.2f;
        int stemSteps = (int)(stemLen);
        for(int s=0;s<=stemSteps;s++){
            float ft=(float)s/stemSteps;
            float sx=cx, sy=cy+ft*stemLen;
            for(int oy=-1;oy<=1;oy++)for(int ox=-1;ox<=1;ox++){
                int ix=(int)sx+ox, iy=(int)sy+oy;
                if(ix<0||ix>=sz||iy<0||iy>=sz) continue;
                float a=clamp01(1.0f-(ox*ox+oy*oy)/3.0f)*0.7f;
                uint8_t*p=&t.data[(iy*sz+ix)*4];
                p[0]=(uint8_t)std::min(255.0f,p[0]+160*a);
                p[1]=(uint8_t)std::min(255.0f,p[1]+140*a);
                p[2]=(uint8_t)std::min(255.0f,p[2]+90*a);
                p[3]=(uint8_t)std::min(255.0f,p[3]+220*a);
            }
        }
    }

    // 绘制丝毛
    for(int i=0;i<cfg.numFilaments;i++){
        float baseAngle;
        if(cfg.fan){
            // 扇形: 在fanHalfAngle范围内分布 (朝上=负Y方向)
            float ft=(float)i/cfg.numFilaments;
            baseAngle = -1.5708f + (ft-0.5f)*2.0f*cfg.fanHalfAngle;
        } else if(cfg.hemisphere){
            // 半球: 仅上半圆 (朝上方向, 即-PI到0)
            float ft=(float)i/cfg.numFilaments;
            baseAngle = -3.14159f + ft*3.14159f;
        } else {
            // 全球: 0~2PI
            baseAngle = (float)i/cfg.numFilaments*6.28318f;
        }
        // 角度随机偏移
        baseAngle += perlin.noise(i*0.3f,0)*0.15f;
        // 长度随机变化
        float lenJitter = 0.75f + perlin2.noise(i*0.7f,1)*0.25f;
        float len = maxLen * lenJitter;

        // 逐段绘制弯曲丝毛
        int steps = std::max(2, (int)(len*0.5f));
        float px = cx, py = cy;
        float curAng = baseAngle;
        for(int s=1;s<=steps;s++){
            float ft2=(float)s/steps;
            float segLen = len/steps;
            curAng += perlin.noise(i*0.5f+ft2*3.0f,0)*cfg.bend;
            float nx=px+cosf(curAng)*segLen;
            float ny=py+sinf(curAng)*segLen;
            float thick = cfg.filamentThick*(1.0f-ft2*0.4f);
            float alpha = (1.0f-ft2*0.6f)*0.85f;
            int rad=(int)thick+1;
            for(int oy=-rad;oy<=rad;oy++)for(int ox=-rad;ox<=rad;ox++){
                int ix=(int)nx+ox,iy=(int)ny+oy;
                if(ix<0||ix>=sz||iy<0||iy>=sz) continue;
                float pa=alpha*clamp01(1.0f-(ox*ox+oy*oy)/((rad+0.5f)*(rad+0.5f)));
                uint8_t*p=&t.data[(iy*sz+ix)*4];
                p[0]=(uint8_t)std::min(255.0f,p[0]+240*pa);
                p[1]=(uint8_t)std::min(255.0f,p[1]+245*pa);
                p[2]=(uint8_t)std::min(255.0f,p[2]+225*pa);
                p[3]=(uint8_t)std::min(255.0f,p[3]+250*pa);
            }
            // 末端绒毛分叉 (带宽度的小段, 而非单像素)
            if(ft2>0.5f){
                int numTips=3+(int)(perlin2.noise(i*2.1f,ft2*5)*2.0f);
                for(int tip=0;tip<numTips;tip++){
                    float tipAng=curAng+perlin2.noise(i*1.3f+tip,ft2*5)*0.8f;
                    float tipLen=segLen*(1.5f+perlin.noise(tip*2.1f,i)*0.6f);
                    float tx=nx+cosf(tipAng)*tipLen;
                    float ty=ny+sinf(tipAng)*tipLen;
                    // 画带宽度的小段
                    int trad=std::max(1,(int)(thick*0.7f));
                    for(int oy2=-trad;oy2<=trad;oy2++)for(int ox2=-trad;ox2<=trad;ox2++){
                        int tix=(int)tx+ox2,tiy=(int)ty+oy2;
                        if(tix>=0&&tix<sz&&tiy>=0&&tiy<sz){
                            float ta=alpha*0.4f*clamp01(1.0f-(ox2*ox2+oy2*oy2)/((trad+0.5f)*(trad+0.5f)));
                            uint8_t*p=&t.data[(tiy*sz+tix)*4];
                            p[0]=(uint8_t)std::min(255.0f,p[0]+235*ta);
                            p[1]=(uint8_t)std::min(255.0f,p[1]+240*ta);
                            p[2]=(uint8_t)std::min(255.0f,p[2]+220*ta);
                            p[3]=(uint8_t)std::min(255.0f,p[3]+240*ta);
                        }
                    }
                }
            }
            px=nx; py=ny;
        }
    }

    // 中心核心: 所有蒲公英都有一个中心结构(种子头/花托)
    {
        float coreR = cfg.hasSeed ? cfg.seedSize*sz : sz*0.05f;
        for(int y=0;y<sz;y++)for(int x=0;x<sz;x++){
            float dx=(float)(x-cx), dy=(float)(y-cy);
            float d=sqrtf(dx*dx+dy*dy);
            if(d<coreR){
                float a=clamp01(1.0f-d/coreR);
                uint8_t*p=&t.data[(y*sz+x)*4];
                if(cfg.hasSeed){
                    // 卵形种子: 暖色
                    float ox=dx/(coreR*0.7f), oy=dy/(coreR*1.1f);
                    float od=sqrtf(ox*ox+oy*oy);
                    if(od<1.0f) a=clamp01(1.0f-od);
                }
                p[0]=(uint8_t)std::min(255.0f,p[0]+200*a);
                p[1]=(uint8_t)std::min(255.0f,p[1]+170*a);
                p[2]=(uint8_t)std::min(255.0f,p[2]+110*a);
                p[3]=(uint8_t)std::min(255.0f,p[3]+255*a);
            }
        }
    }
    return t;
}
// ============================================================================
Texture generateSmokeVariant(int variant, uint32_t seed) {
    // 烟雾=有机团状云: 多层FBM噪声形成不规则blob, 不是柱状/梯形
    int sz=128; Texture t=makeTex(sz,sz);
    PerlinNoise2D perlin(seed+variant*31);
    PerlinNoise2D perlin2(seed+variant*31+100);
    PerlinNoise2D perlin3(seed+variant*31+200);
    float cx=sz*0.5f, cy=sz*0.5f;

    // 颜色 & 密度参数
    float R=0.4f,G=0.4f,B=0.4f, densityScale=1.0f;
    float blobSize=0.35f; // blob基础半径
    switch(variant){
        case 0: R=0.15f;G=0.13f;B=0.10f; densityScale=1.2f; blobSize=0.38f; break; // 黑烟
        case 1: R=0.45f;G=0.45f;B=0.45f; densityScale=0.9f; blobSize=0.35f; break; // 灰烟
        case 2: R=0.7f;G=0.7f;B=0.7f; densityScale=0.7f; blobSize=0.40f; break;    // 白烟
        case 3: R=0.35f;G=0.25f;B=0.12f; densityScale=1.3f; blobSize=0.36f; break; // 油烟(褐)
        case 4: R=0.12f;G=0.10f;B=0.08f; densityScale=1.4f; blobSize=0.42f; break; // 浓烟
        case 5: R=0.6f;G=0.6f;B=0.6f; densityScale=0.5f; blobSize=0.45f; break;    // 薄雾
        case 6: R=0.35f;G=0.55f;B=0.22f; densityScale=0.8f; blobSize=0.37f; break; // 毒雾(绿)
        case 7: R=0.45f;G=0.32f;B=0.15f; densityScale=1.1f; blobSize=0.39f; break; // 爆炸烟(橙棕)
        case 8: R=0.6f;G=0.6f;B=0.63f; densityScale=0.6f; blobSize=0.43f; break;   // 香烟(蓝灰)
        case 9: R=0.3f;G=0.2f;B=0.14f; densityScale=1.2f; blobSize=0.36f; break;   // 火山烟
    }

    for(int y=0;y<sz;y++)for(int x=0;x<sz;x++){
        float nx=(x-cx)/(sz*0.5f), ny=(y-cy)/(sz*0.5f);
        float r=sqrtf(nx*nx+ny*ny);
        // 有机blob形状: 用噪声扰动圆形边缘
        float edgeWarp = fbm2D(perlin, nx*2.5f, ny*2.5f, 4)*0.22f;
        float blob = blobSize + edgeWarp - r;
        float aa = clamp01(blob*3.5f);
        if(aa<0.01f) continue;
        // 烟雾内部密度: 多层湍流
        float turb1 = turbulence2D(perlin2, nx*4.0f, ny*4.0f, 5);
        float turb2 = turbulence2D(perlin3, nx*8.0f, ny*8.0f, 3);
        float density = aa * (0.35f + turb1*0.45f + turb2*0.20f) * densityScale;
        density = clamp01(density);
        uint8_t*p=&t.data[(y*sz+x)*4];
        p[0]=(uint8_t)(R*255*density*1.2f+20);
        p[1]=(uint8_t)(G*255*density*1.2f+20);
        p[2]=(uint8_t)(B*255*density*1.2f+20);
        p[3]=(uint8_t)(255*density);
    }
    return t;
}

// ============================================================================
// 萤火虫变体 — 10种不同发光形态
// ============================================================================
Texture generateFireflyVariant(int variant, uint32_t seed) {
    // Firefly: glowing dot with soft radial falloff + subtle wing shimmer
    // All variants are natural firefly glows, varying size/hue/intensity
    int sz=64; Texture t=makeTex(sz,sz);
    float cx=sz*0.5f, cy=sz*0.5f;
    PerlinNoise2D perlin(seed+variant*37);

    // Per-variant parameters: core size, glow size, color
    float coreR, glowR;
    float R=255, G=255, B=120;
    switch(variant){
        case 0: coreR=2.5f; glowR=12.0f; break;                      // standard yellow-green
        case 1: coreR=2.0f; glowR=10.0f; R=200; G=255; B=80; break;  // bright green
        case 2: coreR=3.0f; glowR=15.0f; R=255; G=240; B=100; break; // large warm
        case 3: coreR=2.2f; glowR=11.0f; R=255; G=220; B=150; break; // amber
        case 4: coreR=1.8f; glowR=9.0f;  R=180; G=255; B=120; break; // small bright
        case 5: coreR=2.8f; glowR=14.0f; R=100; G=255; B=200; break; // cyan-tinted (rare)
        case 6: coreR=2.3f; glowR=11.0f; R=255; G=200; B=80; break;  // orange (rare)
        case 7: coreR=2.6f; glowR=13.0f; R=255; G=255; B=180; break; // warm white
        case 8: coreR=1.5f; glowR=8.0f;  R=200; G=255; B=100; break; // tiny
        default: coreR=2.5f; glowR=12.0f; break;                      // standard
    }

    for(int y=0;y<sz;y++)for(int x=0;x<sz;x++){
        float dx=x-cx, dy=y-cy;
        float r=sqrtf(dx*dx+dy*dy);
        // Core: bright solid center
        float core = clamp01(1.0f - r/coreR);
        // Glow: soft exponential falloff
        float glow = expf(-r*r / (glowR*glowR*0.5f)) * 0.6f;
        // Subtle shimmer from noise (not rings or geometric patterns)
        float shimmer = perlin.noise(x*0.15f, y*0.15f) * 0.08f;
        float alpha = clamp01(core + glow + shimmer);
        if(alpha < 0.01f) continue;

        uint8_t*p=&t.data[(y*sz+x)*4];
        // Brightness: core is full bright, glow fades
        float brightness = core + glow*0.5f;
        p[0]=(uint8_t)(R * brightness);
        p[1]=(uint8_t)(G * brightness);
        p[2]=(uint8_t)(B * brightness);
        p[3]=(uint8_t)(255*alpha);
    }
    return t;
}

// ============================================================================
// 烟花粒子贴图 — 单个亮点+短拖尾 (非预乘alpha)
// 整体烟花效果由粒子系统发射大量此类粒子形成
// ============================================================================
Texture generateFireworkVariant(int variant, uint32_t seed) {
    int sz=64; Texture t=makeTex(sz,sz);
    float cx=sz*0.5f, cy=sz*0.5f;
    PerlinNoise2D perlin(seed+variant*41);

    // 颜色 (不同烟花颜色)
    float R=255,G=200,B=80;
    switch(variant%5){
        case 0: R=255;G=200;B=80; break;   // 金
        case 1: R=255;G=100;B=100; break;  // 红
        case 2: R=100;G=200;B=255; break;  // 蓝
        case 3: R=200;G=100;B=255; break;  // 紫
        case 4: R=100;G=255;B=150; break;  // 绿
    }

    // 不同变体: 核心大小/光晕大小/拖尾方向
    float coreSize, glowSize;
    float trailAngle; // 拖尾方向(弧度), 不同变体方向不同
    float trailLen;   // 拖尾长度
    switch(variant){
        case 0: coreSize=2.5f; glowSize=8; trailAngle=-1.57f; trailLen=14; break;  // 向上拖尾
        case 1: coreSize=2.0f; glowSize=6; trailAngle=-1.2f; trailLen=10; break;  // 左上
        case 2: coreSize=3.0f; glowSize=10;trailAngle=-2.0f; trailLen=16; break;  // 右上
        case 3: coreSize=2.2f; glowSize=7; trailAngle= 1.57f; trailLen=12; break;  // 向下
        case 4: coreSize=1.8f; glowSize=5; trailAngle=-0.8f; trailLen=18; break;  // 长拖尾左上
        case 5: coreSize=2.8f; glowSize=9; trailAngle= 2.4f; trailLen= 8; break;  // 短拖尾右下
        case 6: coreSize=2.0f; glowSize=8; trailAngle=-1.8f; trailLen=20; break;  // 长拖尾右上
        case 7: coreSize=3.2f; glowSize=11;trailAngle=-1.0f; trailLen=15; break;  // 大核心左上
        case 8: coreSize=1.5f; glowSize=4; trailAngle= 2.0f; trailLen=22; break;  // 细长右下
        default:coreSize=2.5f; glowSize=8; trailAngle=-1.4f; trailLen=13; break;  // 标准
    }

    // 绘制光晕
    for(int y=0;y<sz;y++)for(int x=0;x<sz;x++){
        float dx=x-cx, dy=y-cy; float r=sqrtf(dx*dx+dy*dy);
        // 核心亮点
        float core = clamp01(1.0f - r/coreSize);
        // 柔光晕
        float glow = clamp01(1.0f - r/glowSize);
        float alpha = std::max(core, glow*0.4f);
        // 拖尾: 从核心沿trailAngle方向的条形
        float tdx=cosf(trailAngle), tdy=sinf(trailAngle);
        // 点到拖尾线段的距离
        float proj = dx*tdx + dy*tdy; // 投影长度
        if(proj > 0.0f && proj < trailLen){
            float perp = fabsf(dx*(-tdy) + dy*tdx); // 垂直距离
            float trailAlpha = clamp01(1.0f - proj/trailLen) * clamp01(1.0f - perp/2.5f) * 0.7f;
            alpha = std::max(alpha, trailAlpha);
        }
        if(alpha < 0.02f) continue;
        uint8_t*p=&t.data[(y*sz+x)*4];
        p[0]=(uint8_t)std::min(255.0f, R);
        p[1]=(uint8_t)std::min(255.0f, G);
        p[2]=(uint8_t)std::min(255.0f, B);
        p[3]=(uint8_t)(255*alpha);
    }
    return t;
}

// ============================================================================
// 冰雹变体 — 10种不同形态
// ============================================================================
Texture generateHailVariant(int variant, uint32_t seed) {
    // 冰雹=不规则冰球/冰块: 噪声扰动的球体, 有冰的高光和裂纹纹理
    int sz=64; Texture t=makeTex(sz,sz);
    PerlinNoise2D perlin(seed+variant*43);
    PerlinNoise2D perlin2(seed+variant*43+60);
    float cx=sz*0.5f, cy=sz*0.5f;

    // 不同变体: 大小/扁度/表面粗糙度
    float radius, squashX, squashY, roughness;
    switch(variant){
        case 0: radius=20; squashX=1.0f; squashY=1.0f; roughness=0.08f; break;   // 标准球形
        case 1: radius=22; squashX=0.8f; squashY=1.0f; roughness=0.10f; break;   // 椭圆
        case 2: radius=18; squashX=1.0f; squashY=0.85f;roughness=0.15f; break;   // 扁圆
        case 3: radius=21; squashX=0.9f; squashY=1.1f; roughness=0.12f; break;   // 竖椭圆
        case 4: radius=24; squashX=1.0f; squashY=1.0f; roughness=0.18f; break;   // 大粗糙球
        case 5: radius=16; squashX=1.0f; squashY=1.0f; roughness=0.06f; break;   // 小光滑球
        case 6: radius=25; squashX=0.85f;squashY=0.9f; roughness=0.14f; break;   // 大冰块
        case 7: radius=14; squashX=1.0f; squashY=1.0f; roughness=0.07f; break;   // 小冰粒
        case 8: radius=19; squashX=0.95f;squashY=0.95f;roughness=0.20f; break;   // 粗糙碎冰
        case 9: radius=23; squashX=0.75f;squashY=1.0f; roughness=0.13f; break;   // 扁平大块
    }

    for(int y=0;y<sz;y++)for(int x=0;x<sz;x++){
        float dx=(x-cx), dy=(y-cy);
        // 归一化坐标用噪声扰动球面
        float nx=dx/sz, ny=dy/sz;
        // 噪声扰动半径 (让球面凹凸不平)
        float bump = perlin.noise(nx*5.0f, ny*5.0f) * roughness;
        float bump2 = perlin2.noise(nx*10.0f, ny*10.0f) * roughness * 0.5f;
        float ax = dx/(radius*squashX + bump*radius);
        float ay = dy/(radius*squashY + bump2*radius);
        float dist = sqrtf(ax*ax + ay*ay);
        float alpha = clamp01(1.0f - dist);
        if(alpha < 0.01f) continue;

        // 冰的高光: 左上方有亮反射
        float hl = clamp01(1.0f - fabsf(dx*0.6f+dy*0.4f)/12.0f) * 0.4f;
        // 表面裂纹纹理
        float crack = turbulence2D(perlin2, nx*8.0f, ny*8.0f, 3);
        float crackDark = (crack > 0.6f) ? 0.2f : 0.0f;
        // 冰色: 浅蓝白
        float Rv = clamp01((220.0f+hl*35.0f-crackDark*40.0f)/255.0f) * alpha;
        float Gv = clamp01((235.0f+hl*20.0f-crackDark*35.0f)/255.0f) * alpha;
        float Bv = clamp01((255.0f-crackDark*20.0f)/255.0f) * alpha;
        uint8_t*p=&t.data[(y*sz+x)*4];
        p[0]=(uint8_t)(Rv*255);
        p[1]=(uint8_t)(Gv*255);
        p[2]=(uint8_t)(Bv*255);
        p[3]=(uint8_t)(255*alpha);
    }
    return t;
}

} // namespace ptex
