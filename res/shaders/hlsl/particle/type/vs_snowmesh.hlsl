        if(type==8u && !flakeBB){
            // 雪雹: 冰雹(hv4/5)+陨石(hv6-9) mesh形变 (flake已billboard化不走此路径)
            // 冰雹: 拉伸+bump软面 / 陨石: 粗粝沟壑+随机弹道拉伸+灼热脉动
            int hv=clamp((int)texIdxF-uTexBase(8),0,9);
            float irreg=clamp(uTypeVfx[8].z,0.0,1.5);
            float bump;
            if(hv<=5){
                // 冰雹: 软面不规则
                float sx[10]={1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00};
                float sy[10]={1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00};
                float sz[10]={1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00,1.00};
                if(hv==4){ sx[hv]=0.96; sy[hv]=1.05; }                    // 圆砾雹: 微纵横差
                else     { sx[hv]=1.04; sy[hv]=0.94; sz[hv]=1.04; }       // 辉光雹: 微棱鼓
                mpos *= float3(sx[hv], sy[hv], sz[hv]);
                bump = perlin3D(mpos*2.8+float3(seed*0.01,seed*0.01,seed*0.01))*(0.02+0.18*irreg);
                mpos += mnor * bump;
            } else {
                // 陨石: 4种陨石观感必须完全不同, 形状轮廓本质分化 —
                //   6陨铁=八面体化棱面钻石轮廓(L1球吸附+强沟壑) / 7熔岩核=球体+下方熔融滴垂
                //   8幽蓝星尘=光滑柔球(近零bump) / 9金焰焰星=泪滴彗头(尾侧锥形拉长)
                float bump;
                if(hv==6){
                    bump = perlin3D(mpos*4.5+float3(seed*0.03,seed*0.03,seed*0.03))*(0.05+0.30*irreg)
                         - abs(perlin3D(mpos*8.0+float3(uTime*0.2,uTime*0.2,uTime*0.2))) * 0.06 * irreg;
                    mpos += mnor * bump;
                    // 八面体化: 球面顶点径→L1球面(八面体) 62%吸附 = 棱面铁陨石轮廓
                    float3 nrm6 = normalize(mpos);
                    float l1 = abs(nrm6.x) + abs(nrm6.y) + abs(nrm6.z);
                    mpos *= lerp(1.0, 1.25/max(l1, 0.4), 0.62);
                    mpos.xz *= float2(1.10, 0.94);            // 微扁 (铁陨石常见扁棱块)
                } else if(hv==7){
                    bump = perlin3D(mpos*3.6+float3(seed*0.02,seed*0.02,seed*0.02))*(0.03+0.20*irreg);
                    mpos += mnor * bump;
                    mpos *= 1.35;                            // 沉缓巨石
                    // 熔融滴垂: 下方(-Y)顶点向下外拉伸 (重力熔融垂泪)
                    float drip7 = clamp(-normalize(mpos).y, 0.0, 1.0);
                    mpos *= 1.0 + 0.22 * drip7*drip7 * (0.7 + 0.3*sin(uTime*2.0+seed*0.01));
                    mpos.y -= drip7*drip7 * 0.28;
                } else if(hv==8){
                    bump = perlin3D(mpos*5.0+float3(seed*0.05,seed*0.05,seed*0.05)) * 0.012;  // 近光滑柔球
                    mpos += mnor * bump;
                    mpos *= 0.78;                            // 疾速小陨
                    mpos *= 1.0 + 0.03*sin(uTime*3.3+seed*0.013);       // 幽光呼吸
                } else {
                    bump = perlin3D(mpos*4.0+float3(seed*0.03,seed*0.03,seed*0.03))*(0.02+0.12*irreg);
                    mpos += mnor * bump;
                    // 泪滴彗头: 头(-Z)圆钝, 尾(+Z)锥形拉长 (弹道方向彗星轮廓;
                    // emit侧hv9姿态已对齐速度方向 → mesh -Z即飞行朝前)
                    float ln9 = max(length(mpos), 1e-3);
                    float t9 = clamp(mpos.z / ln9, -1.0, 1.0);
                    float cone = (t9 > 0.0) ? (1.0 - 0.52*t9*t9) : (1.0 + 0.12*t9*t9);
                    mpos.x *= cone; mpos.y *= cone;
                    mpos.z *= (t9 > 0.0) ? 1.95 : 1.05;
                }
                // 灼热脉动微缩放 (自发光陨石呼吸感)
                mpos *= 1.0 + 0.012*sin(uTime*7.0+seed*0.01);
            }
            float squash = clamp(shapeParam*0.25, 0.0, 0.45);
            mpos.y *= (1.0 - squash*0.5);
            mpos.xz *= (1.0 + squash*0.3);
            mnor = normalize(mnor);
        }