    if(type==6u){
        // 物种体长比例 — 单chunk基础mesh全长0.432, 物种体型
        // 由kFishScale(动画块)拉伸后fullLenF=0.432×sz; spScale=体长层级:
        //   以小鱼当前尺寸为基准1 — 小鱼1.00/大鱼3.00/
        //   锦鲤5.00(红金同)/鲑鱼4.00; 群槽5-9=对应成员物种dup(5小鱼群/6大鱼群/
        //   7锦鲤群/8鲑鱼群/9洄游群)
        // 可见全长 = 1.75 × size × spScale[fsv] (×screenScale); size默认10
        int fsvS = clamp((int)texIdxF-62, 0, 9);
        static const float spScale[10]={1.00,3.00,5.00,5.00,4.00,1.00,3.00,5.00,4.00,4.00};
        static const float fullLenF[10]={0.713,0.713,0.613,0.613,0.799,0.713,0.713,0.613,0.799,0.799}; // 0.432×kFishScale.sz (小鱼sz1.65同大鱼)
        sizeMul = (spScale[fsvS] * 1.75) / fullLenF[fsvS];
        // 出生=纯尺寸渐变(墙钟) —
        // 出生时刻存extra.z槽(base+22, cs_emit/cpuBurstEmitFish写入
        // uElapsedTime+0.6偏移编码, 配额语义">0.5"恒成立; 物理CS活鱼期间
        // 从不写extra.z)。1px→全尺寸0.9s平滑长大; 解码
        // (uTime+0.6)-stamp≡粒子真实年龄(与stamp写入同源env_.time域)。
        float birthStamp = pdF(base+22);
        // 淡入=0.66s线性 1px→全尺寸 — 出生即1px且每帧匀速可感知长大;
        // 淡出同步0.66s(见deathScale)。
        float growW = clamp(((uTime + 0.6) - birthStamp) * 1.5151515, 0.0, 1.0);
        float pxFull = size * sizeMul * fullLenF[fsvS] * screenScale;
        float onePx = 1.0 / max(pxFull, 1.0);
        float remainSecVS = vLifeRatio * initLife;
        float deathScale = smoothstep(0.0, 0.66, remainSecVS);
        sizeMul *= lerp(onePx, 1.0, growW) * deathScale;
        // 逆风侧(洄游mode3)/固定位置(mode4)鱼**上小下大** — 图片底部原大小
        // (×1.0), 图片顶部×(1−T), 线性过渡; T=水波透视效果参数(Ripple emitter
        // vfxE, uRippleB.x同源, 无独立滑条)。v=图片高度坐标(底=1/顶=0), 由
        // uFishMaskRect鱼域→mask局部换算(与cs_physics maskLocal19同源, 含旋转)。
        // 门控=fishWaterF单一(水面鱼=透视上小下大, 全图/顶部/底部/逆风侧/
        // 固定位置一律生效)。出生渐变mix(1px→全尺寸)与本因子相乘=出生即按
        // 当前高度透视正确。
        // #10443: 全屏(mode5)鱼不遵守水面mask鱼上小下大规则 — 恒原大小
        // (整屏覆盖语义, 与水面mask域无关; T21置0旁路整块)。
        if(fishWaterF > 0.5){
            int emIdP = (int)pdF(base+21);
            if(emIdP >= 0 && emIdP < uEmitterWindCount){
                float T21 = clamp(uRippleB.x, 0.0, 1.0);
                float emModeP = emitters[emIdP].extraParams.x;   // emitPositionMode
                if(emModeP > 4.5 && emModeP < 5.5) T21 = 0.0;
                if(T21 > 0.003){
                    float2 d21 = float2(pos.x - uFishMaskRect.x,
                                    uFishMaskRect.y - pos.y);
                    float2 l21 = float2(
                        uWaterMaskCosSin.x*d21.x + uWaterMaskCosSin.y*d21.y,
                        -uWaterMaskCosSin.y*d21.x + uWaterMaskCosSin.x*d21.y);
                    float v21 = clamp(l21.y / max(2.0*uFishMaskRect.w, 1.0)
                                      + 0.5, 0.0, 1.0);
                    // 参考域=**水域纵向范围** — 按水域v区间[uFishPerspSpan.x=水顶,
                    // .y=水底]重映射: 水域顶=×(1-T)满量程上小下大, 全图水域
                    // 区间[0,1]语义不变。出生即按当前高度透视正确(grow渐变与
                    // 本因子相乘)。
                    float vS21 = clamp((v21 - uFishPerspSpan.x)
                                     / max(uFishPerspSpan.y - uFishPerspSpan.x,
                                            0.001), 0.0, 1.0);
                    sizeMul *= 1.0 - T21 * (1.0 - vS21);
                }
            }
        }
    }