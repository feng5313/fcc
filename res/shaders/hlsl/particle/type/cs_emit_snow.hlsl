// [cs_emit|switch] 雪雹 (pt8)
// hv0-3雪flake(轻灵翻滚) / hv4-5冰雹(hv4随机大小) / hv6-9陨石(斜向高速入场)
// 家族尺寸统一由VS sizeMul标定, emit侧不做家族缩放(避免双重缩放
// 把冰雹/陨石压得过小)
if(pt==8u){
    int hv=int(min(variant,9u));
    // 雪花/冰雹/陨石 初速=终端坠速(恒速落地, 无收敛段):
    // famK家族坠速表 — 与cs_physics fallTargetPx家族表严格同值(单源双写):
    //   flake0.07(112@1600) / 冰雹1.2 / 陨铁1.75 / 熔岩1.30
    //   / 星尘0.95 / 焰星2.05。出生vel=dir×sp×famK=终端坠速;
    //   cs_physics approach仅回弹风扰(起点=终点, 分级approach=坠感保留)
    float famK = (hv<=3) ? 0.07 : (hv<=5) ? 1.2
               : (hv==6) ? 1.75 : (hv==7) ? 1.30 : (hv==8) ? 0.95 : 2.05;
    // #2720 世界尺度(与b2 fallTargetPx同源): k=图片渲染高/1000(图片高=100m),
    // uWorldScaleE直传(CPU实时imgRect单源); ≤0回退uEmitImgBounds半高×2/屏幕。
    // 滑条路径出生坠速×k; 天气绝对通道(emitShift.w)CPU已按图片高换算不缩放
    float wkE = (uWorldScaleE.x > 0.0) ? uWorldScaleE.x
              : (uEmitImgBounds.w > 0.5) ? (uEmitImgBounds.w * 2.0 / 1000.0)
              : (max(uWaterMaskScreen.x, uWaterMaskScreen.y) / 1000.0);
    float vFall = sp * famK * wkE;
    // #10251: 天气真实坠速(米制换算本屏px/s, emitShift.w绝对通道) —
    // 出生vel=终端坠速(雪花hv0-3/冰雹hv4-5, 与b2 fallTargetPx同源)
    if(hv <= 5 && e.emitShift.w > 0.5) vFall = e.emitShift.w;
    if(hv<=3){
        psize *= lerp(0.95, 1.30, rnd());
        vel = dir * vFall;
        // 姿态偏置: 初始pitch收敛到面向相机侧(±40°), 保留yaw/roll随机+轻旋翻滚
        // (全随机0~π会导致约半数flake纯侧视→薄线不可见)
        shapeParam=0.35+rnd()*0.30; initPitch=(rnd()-0.5)*1.4;
        irv=(rnd()-0.5)*4.0; ipv=(rnd()-0.5)*3.0; iyv=(rnd()-0.5)*2.5;
    } else if(hv<=5){
        float hsz = (hv==4) ? lerp(0.65, 1.45, rnd()) : 1.10;   // 圆砾雹: 随机大小
        psize *= hsz;
        vel = dir * vFall;
        shapeParam=0.15+rnd()*0.35; initPitch=rnd()*3.14159;
        irv=(rnd()-0.5)*6.0; ipv=(rnd()-0.5)*5.0; iyv=(rnd()-0.5)*4.0;
    } else {
        // 陨石: 斜向下高速弹道 (落地触发爆裂→见cs_physics t8块)
        // 4种陨石姿态互不相同:
        //   6陨铁=狂暴翻滚(铁块乱滚) / 7熔岩核=缓慢沉稳滚落(巨岩 inertia)
        //   8幽蓝星尘=轻微漂摆(光尘悬浮) / 9金焰焰星=弹道稳定头朝前(彗星不翻滚!
        //   mesh沿-Z拉长→yaw/pitch对齐速度方向, 微进动)
        shapeParam=0.12+rnd()*0.28;
        float mAng=rnd()*6.2831853;
        float vx9=cos(mAng), vy9=-1.1-rnd()*1.3, vz9=sin(mAng);
        // 特写静态展台(viewParams.w, 同cs_physics boltStatic) → vFall=0
        // 原地展示形态+双层辉光融合本体
        if(em >= 0 && em < int(uEmitterCount) && emitters[em].viewParams.w > 0.5)
            vFall = 0.0;
        vel=normalize(float3(vx9,vy9,vz9))*vFall;
        int hv9=int(min(variant,9u));
        if(hv9==6){                                   // 陨铁: 最狂暴
            initPitch=rnd()*3.14159;
            irv=(rnd()-0.5)*28.0; ipv=(rnd()-0.5)*20.0; iyv=(rnd()-0.5)*16.0;
        } else if(hv9==7){                            // 熔岩核: 沉缓
            initPitch=rnd()*3.14159;
            irv=(rnd()-0.5)*9.0; ipv=(rnd()-0.5)*7.0; iyv=(rnd()-0.5)*6.0;
        } else if(hv9==8){                            // 星尘: 漂摆
            initPitch=rnd()*3.14159;
            irv=(rnd()-0.5)*5.0; ipv=(rnd()-0.5)*4.0; iyv=(rnd()-0.5)*3.0;
        } else {                                      // 焰星: 弹道对齐
            // 头(-Z)指向飞行方向 (与鱼/鸟heading公式同源 yaw=atan(-vx,-vz))
            iyv = atan2(-vx9, -vz9);
            initPitch = atan2(vy9, sqrt(vx9*vx9+vz9*vz9));
            irv=(rnd()-0.5)*1.6; ipv=(rnd()-0.5)*1.2; // 仅微进动, 不翻滚
        }
    }
}
