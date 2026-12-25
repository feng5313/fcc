// ============================================================================
// [cs_emit_mid.hlsl] 发射CS公共中段 (#2597 cs_emit拆分§3.1)
// = 原 cs_emit.hlsl L418-899 原样(rng种子/形状采样/初速/寿命/变体解析/
// switch内置case/isVolType) , 类型专属块按宿主宏门预处理裁剪:
//   宿主在include前 #define EMIT_U_{SPARK|BIRD|FISH|SNOW|FIRE|FW|GEN} 之一;
//   跨宿主块: 鸟初速=BIRD / 鱼初速+ceE=FISH|GEN / 叶反推+mode5+switch=GEN /
//   z分层=GEN|SPARK / 雪雹反推=SNOW / 烟花texIdx分支体=FW。
// 声明行(tpE/aliasE/leafRT/leafZT/precipRT/meteRoll)全宿主保留
// (post段消费)。片段include点在宿主文件(本文件之后)。
// ============================================================================
    rngState=uint(pi*2654435761u+ei*40503u+li*65521u+uTimeSeed);
    float3 pos=e.posShape.xyz; uint sh=uint(e.posShape.w); float3 sz=e.sizeDir.xyz;
    if(sh==1)pos+=float3((rnd()-0.5)*sz.x,(rnd()-0.5)*sz.y,(rnd()-0.5)*sz.z);
    else if(sh==2){float t=rnd()*6.2832,ph=acos(2.0*rnd()-1.0),r=pow(rnd(),1.0/3.0);pos+=float3(r*sin(ph)*cos(t)*sz.x,r*sin(ph)*sin(t)*sz.y,r*cos(ph)*sz.z);}
    else if(sh==3){float a=rnd()*6.2832,r=sqrt(rnd());pos+=float3(cos(a)*r*sz.x,0.0,sin(a)*r*sz.z);}
    else if(sh==5){float a=rnd()*e.dirCone.w,az=rnd()*6.2832,r=tan(a)*sz.y;pos+=float3(cos(az)*r,0.0,sin(az)*r);}
    // DiskXY — XY平面圆盘(均匀面积采样 r=sqrt(u)*R): 固定位置+半径的出生点
    // 流光例外(#2416风主令): 光影=精确点光源, 固定位置必须零偏移在x,y
    // 坐标(禁止随机位置; 半径区域由粒子quad光照半径承载, 非出生散布)
    else if(sh==6){
        float a=rnd()*6.2832,r=sqrt(rnd());
        if(uint(e.typeParams.x)==4u) r=0.0;
        pos+=float3(cos(a)*r*sz.x,sin(a)*r*sz.y,0.0);
        // (#12902七④)烟雾出生z向散布: 打破z=0平面薄饼(旧场厚度仅2×球半径
        // 扁盒=白云乌云椭圆根因); sz.z=CPU端per-variant竖比(团状0.6/柱状0.3)
        if(uint(e.typeParams.x)==12u) pos.z+=(rnd()-0.5)*sz.z;
    }
    float3 dir=e.dirCone.xyz; float cr=e.dirCone.w;
    if(cr>0.0){float t=rnd()*cr,ph=rnd()*6.2832;dir=normalize(dir+float3(sin(t)*cos(ph),sin(t)*sin(ph),cos(t))*0.5);}
    float sp=e.emitParams.y+(rnd()-0.5)*2.0*e.emitParams.z;
#if defined(EMIT_U_GEN)
    // 昆虫飞行速度倍率 — 发射初速×flyMul (1=原生)
    // 飞鸟(type5)同乘flyMul; 且初速方向取水平随机 (dir.y=0)
    if(uint(e.typeParams.x)==16u){
        float flyMul = clamp(e.emitParams.w, 0.0, 3.0);
        sp = max(sp, 1.0) * flyMul;
    }
#endif
#if defined(EMIT_U_BIRD)
    if(uint(e.typeParams.x)==5u){
        float flyMul = clamp(e.emitParams.w, 0.0, 3.0);
        sp = max(sp, 1.0) * flyMul;
        int emitMode = int(e.extraParams.x + 0.5);
        if(emitMode==3){
            // 逆风侧: 横向穿越, 初速沿 dirCone.x (CPU按风向水平分量写入)
            // 出生即3D — y/z适度扰动 (真实飞行微起伏+纵深)
            float dirX = (abs(e.dirCone.x) > 0.01) ? sign(e.dirCone.x) : 1.0;
            dir = normalize(float3(dirX, (rnd()-0.5)*0.18, (rnd()-0.5)*0.35));
            sp = max(sp, 40.0);
        } else if(sp > 0.5){
            // 真3D出生: 水平主导+适度垂直/纵深扰动 (非纯XY平面=避免2D飞行观感)
            float hAng = rnd() * 6.28318;
            dir = normalize(float3(cos(hAng), (rnd()-0.5)*0.3, (rnd()-0.5)*0.7));
        } else if(dot(dir, dir) < 0.01){
            dir = float3(1.0, 0.0, 0.0);   // 特写零方向兜底: iyv=atan(-1,0)=-π/2 头朝+X
        }
    }
#endif
    // 鱼群(type6) — 初速参照飞鸟: 真3D出生=水平主导+适度垂直/纵深扰动;
    // mode3逆风侧=初速沿dirCone.xy(逆水波风向2D单位向量,CPU写入)
    // + z扰动; 特写sp=0保留发射方向(侧影展示, CS特写块锁定朝向)
    // mode3初速与cs_physics cruiseDir3严格同源 —
    // 屏幕纵向按视角拆分世界Y/Z(cosθ/sinθ, vy保底0.35), 纯vy初速在俯视下
    // yaw无从表达=出生即侧身平移一帧起步
    // 动态类型: 同鱼初速块(flyMul/3D出生/mode3) — 行为域查表
    uint tpE = uint(e.typeParams.x);
    bool aliasE = (uBehaviorAlias[min(tpE, 63u) >> 2][min(tpE, 63u) & 3] != tpE);
#if defined(EMIT_U_FISH) || defined(EMIT_U_GEN)
    // 出生判定用视投影角(与vs/cs_physics b3修正链同源):
    // 水面鱼未动滑条(默认0.5)→俯视0; 特写展台→平视(锚0°Δ=0)。
    // 出生mask判定/场点=屏幕域(fishScrXY), Δ=0恒等。初速块/出生块共用。
    float ceE = 1.0, seE = 0.0;
    {
        float tVe = clamp(e.viewParams.x, 0.0, 1.0);
        bool wfE = e.viewParams.y > 0.5;
        bool swE = e.viewParams.w > 0.5;
        if(wfE && abs(tVe - 0.5) < 0.001) tVe = 0.0;
        if(swE) tVe = 0.5;
        float angE = (tVe < 0.5) ? lerp(1.5708, 0.0, tVe * 2.0)
                                 : lerp(0.0, -1.5708, (tVe - 0.5) * 2.0);
        float dE = angE - (swE ? 0.0 : 1.5708);
        ceE = cos(dE);
        seE = sin(dE);
    }
    if(tpE == 6u || aliasE){
        float flyMulF = clamp(e.emitParams.w, 0.0, 3.0);
        sp = max(sp, 1.0) * flyMulF;
        int emitModeF = int(e.extraParams.x + 0.5);
        // 洄游群(锁定variant9=textureIndex-typeBase==9)
        // 初速与mode3同门(fishModeE), 方向源=自身风向: windEnv.xy(顺风; 风力=0
        // 时xy=(0,0)缺失)→dirCone.xy(CPU已携带自身风向单位向量)兜底;
        // mode3方向源=dirCone.xy(逆水波风向)不变。出生即沿洄游向(零转向瞬态)
        // 仅内置type6洄游 — 动态类型own-domain(v9=真实物种)不得当洄游群
        bool mig9E = (e.extraParams.z > 0.5)
                  && (uint(max(0.0, e.typeParams.y - e.extraParams.w)) == 9u)
                  && !aliasE;
        int fishModeE = mig9E ? 3 : emitModeF;
        if(fishModeE==3){
            float2 dwF3 = (mig9E && dot(e.windEnv.xy, e.windEnv.xy) > 0.01)
                      ? e.windEnv.xy : e.dirCone.xy;
            if(dot(dwF3, dwF3) > 0.01){
                float2 d2F3 = normalize(dwF3);
                dir = normalize(float3(d2F3, (rnd()-0.5)*0.35));
            } else {
                // 回退: 水平横穿 (dirCone.xy未写入的兼容路径)
                float dirXF = (abs(e.dirCone.x) > 0.01) ? sign(e.dirCone.x) : 1.0;
                dir = normalize(float3(dirXF, (rnd()-0.5)*0.18, (rnd()-0.5)*0.35));
            }
            sp = max(sp, 40.0);
        } else if(sp > 0.5){
            float hAngF = rnd() * 6.28318;
            dir = normalize(float3(cos(hAngF), sin(hAngF), (rnd()-0.5)*0.25));
            // 出生初速朝场最近深水点±25°(窄扇保留个体差异; 宽扇含朝上
            // 分量会让出生瞬间y冲出水面)。
            // 初速大小减半(180→90px/s, 0.3s位移45px在软带35px内可被v22b
            // 拦停; 成年后seek快速恢复巡航, 视觉先缓后快=自然)。
            // mask未激活/场不可用时保持随机(无水语义不变)。
            // 场点/方向=屏幕域(视投影), 经fishScrDir3逆映射平面3D
            // (Δ=0恒等旧2D语义)。
            if(uWaterMaskActive > 0.5 && waterFieldOk()){
                float2 scrEw = fishScrXY(pos, ceE, seE);
                float2 dwE = waterFieldAt(scrEw, true) - scrEw;
                float dwL = length(dwE);
                if(dwL > 1.0){
                    float3 dw3 = fishScrDir3(dwE / dwL, ceE, seE);
                    float aW = atan2(dw3.y, dw3.x) + (rnd() - 0.5) * 0.8727;
                    dir = normalize(float3(cos(aW), sin(aW),
                                           dw3.z * 0.5 + (rnd()-0.5)*0.25));
                    sp *= 0.5;
                }
            }
        } else if(dot(dir, dir) < 0.01){
            dir = float3(1.0, 0.0, 0.0);   // 特写零方向兜底: 头朝+X侧影
        }
        // 出生域=世界系水面xy(俯视锚90°面) — 出生点或初速
        // 朝域外时收到域内并转向内侧, 全鱼统一。
        if(fishModeE != 3){
            float2 hhE = max(uWaterMaskScreen, float2(64.0, 64.0)) * 0.41;
            if(any(abs(pos.xy) > hhE))
                pos.xy = clamp(pos.xy, -hhE * 0.72, hhE * 0.72);
            float2 dxy = dir.xy;
            float dl = length(dxy);
            if(dl > 1e-4){
                float2 dn = dxy / dl;
                float rxE = 1e5, ryE = 1e5;
                if(dn.x > 1e-4) rxE = (hhE.x - pos.x) / dn.x;
                else if(dn.x < -1e-4) rxE = (-hhE.x - pos.x) / dn.x;
                if(dn.y > 1e-4) ryE = (hhE.y - pos.y) / dn.y;
                else if(dn.y < -1e-4) ryE = (-hhE.y - pos.y) / dn.y;
                if(min(rxE, ryE) < 160.0){
                    float2 inw = -pos.xy;
                    float il = length(inw);
                    dxy = (il > 8.0) ? normalize(lerp(dn, inw / il, 0.85)) : -dn;
                    dir = normalize(float3(dxy, dir.z));
                }
            }
        }
    }
#endif
    float3 vel=dir*sp;
    // 寿命禁止随机,严格=参数 — 除雨(7)/水波(14,15)/闪电(9)/
    // 烟花(13)/流光(4)五大类外, lifeParams.y方差不再消费(随机寿命不守参数值,
    // 且跨29.9无限寿命边界造成同批粒子生死混合)
    uint pt=uint(e.typeParams.x);
    // 动态类型: 行为域重映射(查表) — 全部 pt==6u 分支(尺寸钳/出生模式/
    // roll白名单/群槽)对alias类型自动生效; 变体域寻址(uTypeVariantCount/
    // own-domain texIdx)用 ptOrig(原始id, registry动态分配)
    const uint ptOrig = pt;
    if (aliasE) { uint pa = uBehaviorAlias[min(ptOrig, 63u) >> 2][min(ptOrig, 63u) & 3]; pt = pa; }
    if(pt==7u && e.emitShift.w > 0.5)
        vel = dir * e.emitShift.w;
    bool leafRT = false;
    float leafZT = 0.0;
#if defined(EMIT_U_GEN)
    // === #9954 叶族出生落点反推 (风主令: 叶/瓣/蒲/纸应落图片底部1/4) ===
    // 旧出生z=发射器带(strata±zHalf) → 落水线y=f(z)近似同值=只落中间一条屏线
    // (#9951落水后重采样漂移=事后爬行补救, 观感仍是先钉线)。现直接以目标落点
    // 反推发射点: 目标屏点=水域纵向带∩图底1/4(mask局部v∈[0.75,0.97], 窄水回退
    // 全span), 逆投影z*(与c2漂浮重采样同式), 出生=目标水线上方fallH — 垂直飘落
    // 命中目标(出生即摊开, 无钉线/无落水后横漂)。
    // 门控: 海洋模式+水mask激活+非特写+shape≠6(DiskXY固定位置=用户构图意图
    // 不改); 目标带8试无实心水=回退旧出生(零回归)。
    // #3483 器物扩展(风主#16986: 发射位置=顶部时器物应与落叶同落图底区域,
    // 参考#3467叶族反推机制): 声明密度的mesh域(beh17/18)同走反推 — 旧出生
    // z=发射器z(≈0)恒定 → 直落waterline(≈图中央横线, 风主#16986实锤); 现落点
    // 同带反推z*(重物自由落体模型, 详见下方artL分支)。
    if(((pt==0u||pt==1u||pt==2u||pt==3u)
        || (pt >= 17u && uTypeDensityEM(min(ptOrig, 63u)) > 0.0))
       && uOceanAlignA.x > 0.5
       && uWaterMaskActive > 0.5 && e.viewParams.w < 0.5){
        // 发射位置门: shape6=DiskXY固定位置(UI用户构图意图不改)。
        // ⚠extraParams.x对叶族=rotationSpeed(≈3.x)非模式值 — 模式经
        // windEnv.w转发(CPU叶族分支写emitPositionMode), mode4在此补门
        if(uint(e.posShape.w) != 6u){
            // 叶mesh家族渲染角(与c2海洋块同源: 无鱼锚90°修正链)
            float tVL = clamp(e.viewParams.x, 0.0, 1.0);
            float angVL = (tVL < 0.5) ? lerp(1.5708, 0.0, tVL * 2.0)
                                      : lerp(0.0, -1.5708, (tVL - 0.5) * 2.0);
            float ceL = cos(angVL), seL = sin(angVL);
            float ceCL = (abs(ceL) < 0.15) ? ((ceL >= 0.0) ? 0.15 : -0.15) : ceL;
            // #3483: 器物(beh17/18)渲染/物理恒等视角(VS meshViewAng=0且c2无
            // Rx旋转) — 反推落点平面y=目标屏y, 不经叶族视角旋转链
            bool artL = (pt >= 17u);
            if(artL){ ceL = 1.0; seL = 0.0; ceCL = 1.0; }
                // 目标v带 = 图底1/4 ∩ 水域span (带空=窄水回退全域span)
                // 上界0.92: 落点离图底留边(#9971 近底水线随漂移穿出RT底=
                // 浮叶沉屏+死循环重生跳动, c2重采样0.90同源收紧)
                float vLoL = max(uFishPerspSpan.x, 0.75);
                float vHiL = min(uFishPerspSpan.y, 0.92);
            if(vHiL - vLoL < 0.04) vLoL = uFishPerspSpan.x;
            for(int tL = 0; tL < 8; tL++){
                float vTL = lerp(vLoL, vHiL, rnd());
                float txL = uFishMaskRect.x + (rnd() - 0.5) * 2.0 * uFishMaskRect.z;
                float syL = uFishMaskRect.y + (0.5 - vTL) * 2.0 * uFishMaskRect.w;
                if(waterMaskAt(float2(txL, syL)) < 0.99) continue;  // 实心水才落
                float pcTL = atan((uOceanAlignB.x - vTL) * 2.0
                                  * tan(max(uOceanAlignB.y, 1e-4) * 0.5));
                float sTL = sin(pcTL);
                if(sTL > -0.02) continue;              // 地平线上方带无效
                float dMTL = -uOceanAlignA.y / sTL;
                float zTL = clamp(uOceanAlignA.w - dMTL / max(uOceanAlignA.z, 1e-7),
                                  -uOceanAlignA.w * 0.50, uOceanAlignA.w * 0.62);
                float yTL = (syL + zTL * seL) / ceCL;  // 落点平面y(贴线, c2钉线同源)
                // #9956 出生区域按发射位置模式 (风主令): 顶部=相机视野上方 /
                // 逆风侧=视野外侧面且风吹入图 / 全图·底部=视野内盒采样(不低于
                // 水线) / 全屏=屏幕上方外部。模式经windEnv.w转发(CPU对叶族写
                // emitPositionMode; 旧盒几何推断对RPC/扩展emitters.add自建
                // 发射器不可靠, 其盒不走applyEmitterPose可为任意几何):
                // 0=全图 1=顶部 2=底部 3=逆风侧 5=全屏(FS系统)
                float dragKL = 0.1 * lerp(0.3, 0.7, rnd());   // 翻转姿态采样
                float vTermL = sqrt(980.0 / dragKL);         // 终端坠速px/s
                // 全局风等效向量(面板风废除): 出生漂移速度=风加速度积分
                float2 wAccL = uGlobalWind.xy * (100.0 * max(e.extraParams.y, 0.0));
                float2 vDriftL = sign(wAccL) * sqrt(abs(wAccL) / dragKL);
                uint modeL = uint(max(e.windEnv.w, 0.0) + 0.5);
                if(modeL == 4u) continue;   // 固定位置: 用户构图意图, 不反推
                                            // (半径≤0.5时shape=Box不触发外层
                                            // shape6门控, 此处等价补门)
                bool topL = (modeL == 1u || modeL == 5u);
                bool sideL = (modeL == 3u);
                if(topL){
                    // 顶部/全屏: 相机视野上方外部带
                    pos.y = uFishMaskRect.w + 14.0
                          + rnd() * uFishMaskRect.w * 0.5;
                }else if(sideL){
                    // 逆风侧: y保留盒采样(侧面带), x由下方风吹入逻辑定
                }else{
                    // 全图/底部: 视野内盒采样, 钳不低于水线上方(防水下出生)
                    pos.y = max(pos.y, yTL + 24.0);
                }
                float tFallL = clamp((pos.y - yTL) / vTermL, 0.3, 30.0);
                // #3483 器物坠速模型: 重物低阻力近自由落体(实测未达终端即落
                // 水, 叶族终端模型会高估坠落时间→漂移补偿过量) — tFall=√(2h/g)
                // (g=980·worldK, uWorldScaleE镜像); 风漂移=½·a·t²等效速度(质量
                // 归一气动全响应); z不随风(b3风=屏幕xy力, 器物z恒定=精确落
                // waterline(zTL)=目标水线, 叶族z风漂移模型不适用)
                if(artL){
                    float gPxL = 980.0 * max(uWorldScaleE.x, 0.001);
                    tFallL = clamp(sqrt(2.0 * max(pos.y - yTL, 1.0) / gPxL),
                                   0.3, 30.0);
                    vDriftL = 0.5 * wAccL * tFallL;
                }
                if(sideL){
                    // 逆风侧: 出生=风的来向侧图外(视野外), 漂移入图命中目标;
                    // 出生深度封顶寿命内可达距离(防半路死图外), 风弱退化图内
                    float wxL = (abs(vDriftL.x) > 0.5) ? sign(vDriftL.x)
                              : (abs(uGlobalWind.x) > 1e-4) ? sign(uGlobalWind.x) : 0.0;
                    float outW = uFishMaskRect.z + 30.0
                               + rnd() * uFishMaskRect.z * 0.55;   // 图外带
                    float tLife = max(e.lifeParams.x * 0.8, 0.5);   // 寿命约束
                    float reachMax = abs(vDriftL.x) * tLife;        // 寿命内最大漂移
                    float depth = min(outW, reachMax * 0.85);
                    if(wxL != 0.0 && abs(vDriftL.x) > 1.0 && depth > 200.0){
                        pos.x = -wxL * depth;                       // 逆风侧图外
                        // 按需漂移时间反推出生高度(封顶寿命80%)
                        float tNeed = clamp((abs(txL - pos.x)) / abs(vDriftL.x),
                                            0.3, tLife);
                        pos.y = yTL + tNeed * vTermL;
                        tFallL = tNeed;
                    }else{
                        pos.x = txL - vDriftL.x * tFallL;           // 风弱: 图内保落点
                    }
                }else{
                    pos.x = txL - vDriftL.x * tFallL;
                }
                // #3483: 器物z=目标深度精确(风z漂移不适用, 见上方模型注释);
                // leafRT/leafZT仅叶族设(器物extra2.y=pitch轨道槽,
                // cs_emit_post若写leafZT会污染姿态)
                pos.z = artL ? zTL : (zTL - vDriftL.y * tFallL);
                vel.xz *= 0.15;
                if(!artL){ leafZT = zTL; leafRT = true; }
                break;
            }
        }
    }
    // #9957 mode5全屏FS(无海洋对齐, 反推块被门控跳过): 叶族出生=屏幕上方
    // 外部带(盒顶上方14~+25%盒高; FS盒=整屏满幅 → 屏顶上方) — 全屏粒子
    // 从屏幕外上方飘入, 不在屏中间凭空出现
    if((pt==0u||pt==1u||pt==2u||pt==3u) && !leafRT && uOceanAlignA.x <= 0.5
       && uint(max(e.windEnv.w, 0.0) + 0.5) == 5u && e.viewParams.w < 0.5){
        float shE = abs(e.sizeDir.y);
        pos.y = shE * 0.5 + 14.0 + rnd() * shE * 0.25;
    }
#endif
#if defined(EMIT_U_GEN) || defined(EMIT_U_SPARK)
    // 非反推路径: 落叶(0)/花瓣(1)/纸片(3)/流光(4) 出生z分层错开防重叠
    // (帧内黄金比例序列铺满带宽, 帧间相位随机; 特写展台跳过保构图确定性)
    if((pt==0u||pt==1u||pt==3u||pt==4u) && !leafRT){
        bool zCloseup = (em >= 0 && em < int(uEmitterCount) && emitters[em].viewParams.w > 0.5);
        if(!zCloseup){
            float zHalf = max(abs(sz.z) * 0.5, 60.0);
            float zStrata = frac(float(li) * 0.6180339887 + rnd());
            pos.z = e.posShape.z + (zStrata - 0.5) * 2.0 * zHalf;
        }
    }
#endif

    bool lifeExact=(pt!=4u && pt!=7u && pt!=9u && pt!=13u && pt!=14u && pt!=15u);
    float life = lifeExact ? max(e.lifeParams.x, 0.1)
                           : max(e.lifeParams.x+(rnd()-0.5)*2.0*e.lifeParams.y,0.1);
    float initLife=life;
    // (initialFill首批不做寿命截断: 截断会让前80%配额的粒子寿命被随机缩短,
    //  与后继粒子参数不一致; 死亡时间随机化已由 lifeVariance 提供)
    float psize=e.lifeParams.z+(rnd()-0.5)*2.0*e.lifeParams.w;
    // #12296 归一化尺寸缩放 — 动态mesh域(id≥18)按registry sizeScale乘算
    // (器物=5: 面板10≈50px@1080; 导入fitLength已含基准=1.0; 内置恒等).
    // 物理端(浮力半径/水线带/涟漪)同读posSize.w → 视觉/物理一致;
    // 摆放pin(physics b1q)同式每帧同步。
    if(ptOrig >= 18u){
        psize *= max(uTypeSizeScaleEM(min(ptOrig, 63u)), 0.0001);
    }
    // #12295 摆放冻结(emitShift.z): 出生尺寸=面板大小精确值(去variance) —
    // 与pin块posSize.w=lifeParams.z×sizeScale逐位一致, 消除首帧尺寸跳变
    // #2617 域门: emitShift.z被流光(4)复用为亮度vfxD(默认0.9>0.5), 仅摆放域
    // (bev∈[0,3]∪[18,∞), 同CPU placeTy)才覆盖psize — 否则流光尺寸被误清variance
    if(e.emitShift.z > 0.5){
        uint bevPz = uBehaviorAlias[min(ptOrig, 63u) >> 2][min(ptOrig, 63u) & 3];
        if(bevPz <= 3u || bevPz >= 18u){
            float szScM = (ptOrig >= 18u) ? max(uTypeSizeScaleEM(min(ptOrig, 63u)), 0.0001) : 1.0;
            psize = max(e.lifeParams.z, 0.1) * szScM;
        }
    }
    float shapeParam=0.0, irv=0.0, ipv=0.0, iyv=0.0;
    float initPitch=0.0;
    float meteRoll = -100.0; // 流星: 首帧roll(速度方向对齐), <-99=非流星用随机roll
    // shapeParam编码: angVel.z
    // 对于叶子/花瓣: shapeParam = aspect ratio (length/width ratio, <1=长条, >1=宽圆)
    // texIdx先计算(需要用于形状参数)
    // 每种类型的实际变体数 (与纹理生成一致)
    // Leaf 10种, Petal 12种, Rain 1种, 流光10种, 飞鸟10种, 其余10种
    // #2432/#2439: type2=轻飘物家族10变体(槽22-31: 蒲公英/羽毛/气球/肥皂泡); 泡泡单变体已并入家族v9
    float numVariants = (pt==0u) ? 10.0 : (pt==1u) ? 12.0
                   : (pt==2u) ? 10.0
                   : (pt==7u) ? 1.0 : (pt==17u) ? 1.0 : 10.0;
    // 动态注册变体域 — uTypeVariantCount=registry注册数(variantDomainCount:
    // 内置≥硬编码默认, 动态=实注册数), Lua注册的新变体可被随机发射选中
    // 按原始类型id取域。#2432: 动态类型(id≥内置18=ParticleType::Count)
    // 域=实注册数取替硬编码默认10 — 上方默认会随机到未分配槽位(垃圾贴图
    // =emitter出生粒子不可见); 内置类型仍为扩域只增不减(默认域语义不变)
    {
        int dvcIdx = min(int(ptOrig), 63);
        int dvc = uTypeVariantCount[dvcIdx >> 2][dvcIdx & 3];
        if (ptOrig >= 18u) numVariants = max(float(dvc), 1.0);
        else if (dvc > int(numVariants)) numVariants = float(dvc);
    }
    // typeBase从CPU端传入(e.extraParams.w = tp.textureIndex = TEX_xxx_BASE)
    // 不再在shader中硬编码, 避免删/增粒子类型时遗漏
    float typeBase = e.extraParams.w;
    float texIdx;
    // extraParams.z: CPU端设置 — 1=锁定变体(textureIndex>=0), 0=随机选择
    if (e.extraParams.z > 0.5) {
        // 锁定变体: 使用精确值
        texIdx = e.typeParams.y;
    } else if (pt == 13u) {
#if defined(EMIT_U_FW)
        // 烟花随机: 同时存在种类 ≤ lifeParams.w (1~10)
        uint maxK = uint(clamp(e.lifeParams.w, 1.0, 10.0));
        uint nActive = 0u;
        uint activeMask = 0u;
        for (uint k = 0u; k < 10u; k++) {
            if (counters[0].fwKindAlive[k] > 0u) { activeMask |= (1u << k); nActive++; }
        }
        uint vPick = 0u;
        if (nActive >= maxK && nActive > 0u) {
            uint pick = uint(floor(rnd() * float(nActive)));
            uint seen = 0u;
            for (uint k = 0u; k < 10u; k++) {
                if ((activeMask & (1u << k)) != 0u) {
                    if (seen == pick) { vPick = k; break; }
                    seen++;
                }
            }
        } else {
            vPick = uint(floor(rnd() * 10.0));
        }
        texIdx = e.typeParams.y + float(vPick);
#endif
    } else {
        // 随机选择变体
        texIdx = e.typeParams.y + floor(rnd()*numVariants);
        // @LUA_INJECT:cs_variant_pick
        // (扩展注入槽: 按变体存活计数+每变体上限重采样texIdx — 随机模式下
        //  每物种数量不超过其默认最大粒子数; 全满员时归还槽位/配额并中止出生。
        //  注入代码上下文: ptOrig/pt/e/pi/em/emMax/typeBase/numVariants/texIdx/rnd()/
        //  particles[]/freeCount/freeIndices/emitterAlive/spanE。未注入=本注释零行为)
    }
    // 变体号解析: texIdx 有两个合法域——
    //   ①类型域 base+variant (v0..15): 随机变体路径
    //   ②动态域 TEX_DYN_BASE+variant-10 = 167+ (variant越过内置数的 atlas槽,
    //     与 particle_textures.h variantAtlasSlot/TEX_DYN_BASE 严格同源):
    //     CPU锁定变体(emitter.textureIndex>=0)时 g.typeParams[1] 已是该值
    //     (uploadEmitterData), 不得再算
    //     texIdx-typeBase二次映射(越界槽+variant被钳15=贴图/变体号全错)。
    // own-domain优先 — 动态域类型(base≥uDynTexBase, registry分配槽段)的
    // texIdx∈[typeBase, typeBase+varDom) ⇒ variant=texIdx-typeBase 直接有效。
    // 仅内置类型域(base<uDynTexBase)的texIdx落动态域才走共享池10-15映射。
    uint variant;
    float dynBE = float(uDynTexBase);
    int ownIdx = min(int(ptOrig), 63);
    bool ownDom = (typeBase >= dynBE && texIdx >= typeBase &&
                   texIdx < typeBase + float(uTypeVariantCount[ownIdx >> 2][ownIdx & 3]));
    if(texIdx >= dynBE && !ownDom) variant = uint(texIdx - dynBE) + 10u;
    else                           variant = uint(max(0.0, texIdx - typeBase));
    // 内置槽域边界: 花瓣12(变体10/11=梅花/腊梅专属槽20/21, 随机路径
    // texIdx=base+10/11是合法内置槽), 其余类型10 — variant越过内置域
    // 才落共享动态池(锚定variant-10, 与variantAtlasSlot同源)。旧逻辑
    // 一律variant>=10即重映射, 梅花/腊梅被错误踢到空动态槽167/168
    // =贴图采空槽UV错乱。
    uint builtinDom = (pt==1u) ? 12u : 10u;
    if(variant >= builtinDom && texIdx < dynBE) texIdx = dynBE + float(variant) - 10.0;
    // 动态mesh域(id≥18)随机模式变体尺寸 — varParams shape.x=变体默认大小
    // (面板域值, ×sizeScale)。风主#12506令: 随机模式完全去除大小随机;
    // #12548令: 发射器物粒子不随机改变大小 — psize=变体默认大小精确值
    // (原#12506的shape.z系数0.66一并去除; shape.x未声明≤0的导入模型回退
    // 面板大小+方差路径, 零回归)。锁定变体(extraParams.z>0.5)/摆放冻结
    // (emitShift.z>0.5, pin每帧重钉posSize.w=面板精确值)不乘算; psize
    // (=posSize.w)后VS视觉/物理浮力半径/碎裂碎片继承全链同步。
    if(ptOrig >= 18u && e.extraParams.z <= 0.5 && e.emitShift.z <= 0.5){
        uint rsTy = min(ptOrig, 63u);
        float4 vsVar = varParams[rsTy * 1024u + variant * 4u];
        if(vsVar.x > 0.0)
            psize = vsVar.x * max(uTypeSizeScaleEM(rsTy), 0.0001);
    }
    bool precipRT = false;
#if defined(EMIT_U_SNOW)
    // === #10150 雪雹出生落点反推 (风主令: 参考落叶#9954, 3D空间粒子) ===
    // 旧出生带z≈0扁平 → 全部同深度 → 同一投影水线(z≈0线, 图片中段)齐刷刷
    // 消失。反推: 目标落点=水域∩图底1/4(叶#9954同带v[0.75,0.92], 窄水回退
    // 全span), 逆投影出生z* → 各flake落到自深度的水线: 雪落水消失/雹砸水花,
    // 天然摊开; 出生=水面矩形上方外部带(叶top同式)。落点列不做风漂预
    // 补偿: 云风漂移直接改变轨迹与落点分布(#9656顶部带同语义, 风可见)。
    // 门控: 海洋模式+水mask+非特写; 8试无有效俯仰=回退旧出生带(零回归)。
    if(pt==8u && variant <= 5u && uOceanAlignA.x > 0.5
       && uWaterMaskActive > 0.5 && e.viewParams.w < 0.5
       && uint(e.posShape.w) != 6u){   // 固定位置出生盘=用户构图意图不改(叶同门)
        float tVP = clamp(e.viewParams.x, 0.0, 1.0);
        float angVP = (tVP < 0.5) ? lerp(1.5708, 0.0, tVP * 2.0)
                                  : lerp(0.0, -1.5708, (tVP - 0.5) * 2.0);
        float ceP = cos(angVP), seP = sin(angVP);
        float ceCP = (abs(ceP) < 0.15) ? ((ceP >= 0.0) ? 0.15 : -0.15) : ceP;
        float vLoP = max(uFishPerspSpan.x, 0.75);
        float vHiP = min(uFishPerspSpan.y, 0.92);
        if(vHiP - vLoP < 0.04) vLoP = uFishPerspSpan.x;
        for(int tP = 0; tP < 8; tP++){
            float vTP = lerp(vLoP, vHiP, rnd());
            float txP = uFishMaskRect.x + (rnd() - 0.5) * 2.0 * uFishMaskRect.z;
            float syP = uFishMaskRect.y + (0.5 - vTP) * 2.0 * uFishMaskRect.w;
            // 雪/雹全图宽下落(与叶不同: 叶必须落在水上漂浮, 雪雹列不限水;
            // 落点列若为陆, c2按屏位走地面分支落到图底=出图消失)
            float pcTP = atan((uOceanAlignB.x - vTP) * 2.0
                              * tan(max(uOceanAlignB.y, 1e-4) * 0.5));
            float sTP = sin(pcTP);
            if(sTP > -0.02) continue;              // 地平线上方带无效
            float dMTP = -uOceanAlignA.y / sTP;
            float zTP = clamp(uOceanAlignA.w - dMTP / max(uOceanAlignA.z, 1e-7),
                              -uOceanAlignA.w * 0.50, uOceanAlignA.w * 0.62);
            float yTP = (syP + zTP * seP) / ceCP;  // 落点平面y(贴自深度水线)
            pos.y = uFishMaskRect.w + 14.0 + rnd() * uFishMaskRect.w * 0.5;
            pos.x = txP;
            pos.z = zTP;
            precipRT = true;
            break;
        }
    }
#endif
#if defined(EMIT_U_GEN)
    switch(pt){
        case 0: { // Leaf — aspect ratio决定空气动力学行为
            static const float la[10] = {0.35,1.08,0.40,1.05,1.28,1.05,1.14,0.59,0.55,0.65};
            shapeParam = la[min(variant,9u)];
            initPitch=rnd()*3.14159; // 扁平粒子: 随机初始倾角→翻滚效果
            if(shapeParam<0.3){ // 细长叶: 偏航摆动为主, 不翻滚
                irv=(rnd()-0.5)*1.0; ipv=(rnd()-0.5)*0.5; iyv=(rnd()-0.5)*4.0;
            } else { // 宽叶: 翻滚+偏航
                irv=(rnd()-0.5)*5.0; ipv=(rnd()-0.5)*4.0; iyv=(rnd()-0.5)*2.0;
            }
            break;
        }
        case 1: { // Petal — aspect + 真实相对大小
            static const float pa[12] = {1.05,0.78,0.78,0.42,0.88,0.18,0.22,0.48,0.68,1.05,0.95,0.82};
            static const float psz[12] = {0.736,0.65,0.78,1.344,0.42,1.55,0.95,0.52,0.85,0.736,0.55,0.40};
            uint vi=min(variant,11u);
            shapeParam = pa[vi];
            psize *= psz[vi];
            initPitch=rnd()*3.14159;
            irv=(rnd()-0.5)*3.0; ipv=(rnd()-0.5)*2.0; iyv=(rnd()-0.5)*3.0;
            break;
        }
        case 2: shapeParam=0.3; initPitch=rnd()*3.14159; irv=(rnd()-0.5)*1.5; ipv=(rnd()-0.5)*1.0; iyv=(rnd()-0.5)*2.0; break;
        case 3: { // Paper: shapeParam varies by variant for mesh VS deformation
            // aspect读variantParams SSBO(默认=硬编码表; Lua改aspect即时生效于新粒子)
            float4 psh = varParams[3*48 + min(variant,15u)*3 + 0];
            shapeParam = max(psh.y, 0.05);
            // 废纸片/彩纸屑(v3揉皱..v9彩虹)出生每片大小随机
            // (0.55~1.5×, 叠加于全局size滑条; 报纸/纸巾/信纸v0-2不受影响;
            //  psize不进cs_physics → 纯视觉随机, 飘落行为仍由fallA/fallB掌控)
            if(variant >= 3u) psize *= 0.55 + rnd() * 0.95;
            // #2551 报纸物理现实: 出生近水平(±72°~103°, b2水平飘降收敛域内)
            // +零初始翻滚/自旋角速度 — 大张报纸空中不旋转(小纸片仍随机乱舞)
            if(variant == 0u){
                initPitch = (rnd() < 0.5 ? 1.0 : -1.0) * (1.25 + rnd() * 0.55);
                irv = (rnd()-0.5)*1.2; ipv = 0.0; iyv = 0.0;
            } else {
                initPitch=rnd()*3.14159; // 扁平粒子: 随机初始倾角
                irv=(rnd()-0.5)*8.0; ipv=(rnd()-0.5)*5.0; iyv=(rnd()-0.5)*3.0;
            }
            break;
        }
        case 7: shapeParam=0.0; break;                  // Rain: 条状billboard
        // case 9(Lightning)槽退役(#2919独立类别删除, 归一化流光·电场sv7)
        case 11: shapeParam=0.0; irv=(rnd()-0.5)*0.2; break;
        case 12: shapeParam=0.0; irv=(rnd()-0.5)*0.15; break;
        case 14: shapeParam=0.75+rnd()*0.7; break; // Splash: 撞击强度
        case 15: shapeParam=0.65+rnd()*0.55; break; // Ripple: 扩散强度
        case 16: {
            // 昆虫: 飞行模式 — 漂浮 + 随机方向 + 翅膀扇动
            shapeParam = float(variant); // 记录变体索引供VS/FS使用
            irv = 0.0;  // rotation.w复用为朝向EMA sin分量状态, 初始0(无置信)
            ipv = 0.0;  // 不翻滚 (angVel.x复用为EMA cos分量, 初始0)
            iyv = 0.0;  // 初始朝向=0(头朝-Z正前方)。yaw持久化在angVel.w由CS状态机管理,
                        // 高速时平滑追踪速度方向, 悬停时冻结 — 禁随机初值(会悬停自旋)
            break;
        }
    }
#endif
    // 体积天气: 严格限制冲向镜头的 Z 速度/尺寸 (防遮蔽+掉帧); 雪花/闪电走 billboard
    // (isVolType在非GEN/FIRE单元恒false — 本单元类型域无vol类型, fxc常量折叠)
#if defined(EMIT_U_GEN) || defined(EMIT_U_FIRE)
    bool isVolType = ((pt>=7u && pt<=12u) && pt!=8u && pt!=9u) || pt==14u || pt==15u;
#else
    bool isVolType = false;
#endif
