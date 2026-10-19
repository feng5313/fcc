// ============================================================================
// cs_emit_fishspawn.hlsl — 鱼群出生预检/出生域重写 (pt6, emit主函数内展开)
// 从 cs_emit.hlsl 拆出 (#10646 类型模块化)。
// 含生物网格格点采样/水面mask rejection/水流源头出生/洄游域采样,
// 块内 return=归还配额不出生 (文本展开后仍在主函数内, 语义等价)。
// 引用外层: psize/pos/vel/e/em/variant/aliasE/ceE/seE 等。
// ============================================================================
    if(pt==6u){
        // 鱼群: 七种鱼大型化(鲨340/鲸380px), 上限与UI滑条一致800; 群鱼由VS二次缩小
        psize = clamp(psize, 10.0, 800.0);
        // 固定位置发射器(mode4): 出生=发射器屏幕XY圆盘(半径=sizeDir全量,
        // 统一半径语义=sizeX=UI圈半径; r==0→sizeDir全0→圆盘退化=出生点
        // (x,y)单点, 活动域全图)
        // + 对称深度带(与CS z独立深度带max(esz.z,220px)匹配)
        int emModeS = int(emitters[em].extraParams.x + 0.5);
        // 洄游群(variant9)出生与mode3全parity — 有效模式
        // 恒mode3(全水域均匀采样铺满各自洄游线), 真实emitter mode不再分流出生
        // (mode4圆盘/mode2底部盒出生会把种群捆在发射域小团, 与洄游语义冲突)
        // 动态类型own-domain(v9=真实物种槽)豁免洄游重映射
        int fishModeS = (variant == 9u && !aliasE) ? 3 : emModeS;
        // 出生预检参数 — 渲染全长近似(psize×spScale×1.75×pxS, 动态
        // alias类型spScale=9槽2.40同物理端clamp(shapeParam,0,9)) + 体轴(出生速度方向)
        float bioLenE = psize * bioSpScaleE(aliasE ? 9u : variant) * 1.75
                      * (max(uWaterMaskScreen.x, uWaterMaskScreen.y) / 1080.0);
        float3  bioFwdE = (length(vel) > 1e-3) ? normalize(vel) : float3(1.0, 0.0, 0.0);
        if(fishModeS == 4){
            float rxS = emitters[em].sizeDir.x;
            float ryS = emitters[em].sizeDir.y;
            // 出生点=生物网格随机格 —
            // 固定位置=视角计算xyr圆柱内随机格(fishDiskSpawn4: 屏幕椭圆盘沿
            // 视轴=圆柱, 俯视盘在水面xy/侧视盘在(x,z)竖直面/斜视投影判定;
            // 特写展台豁免平面盘)。
            // 固定位置+半径超出水面mask时防出生在mask外:
            // mask激活即rejection; 全败不出生(归还配额, 下帧重试;
            // freeList槽由帧首defrag全量重建自愈)。
            // 出生阈值=实心1.0(>0.99), 软边blur带整体禁出生;
            // 深水无源(窄浅溪全soft)由fishBirthWaterSample场fallback兜底,
            // 全域无实心水=不出生。
            // 水命中过=发射域有水, 格满是瞬态(死亡格子随kill释放)→不出生
            // 下帧重试, 杜绝fallback偏移到盘外水域; 只有发射域全旱(零水命中)
            // 才fallback水域保活(窄浅溪语义不变)。
            // 9试统一承载圆柱格点+水域+出生格空槽rejection; 无mask时
            // 仅查格(bioBirthBlocked自门控uBioGrid.x)。
            bool born4 = false, waterHit4 = false;
            for(int t4 = 0; t4 < 9 && !born4; t4++){
                if(!fishDiskSpawn4(e.posShape.xyz, rxS, ryS,
                                   emitters[em].viewParams.x,
                                   emitters[em].viewParams.w > 0.5,
                                   max(abs(emitters[em].sizeDir.z) * 0.20, 88.0),
                                   pos))
                    continue;
                if(uWaterMaskActive > 0.5){
                    // #2079 出生z限带(先钳后查): 盘z自由度同样可落等值线
                    // 远端(特写se≈0带=半域不钳, 零回归)
                    pos.z = fishSpawnZBand(pos.z, ceE, seE);
                    if(waterMaskAt(fishScrXY(pos, ceE, seE)) > 0.99){
                        waterHit4 = true;
                        born4 = !bioBirthBlocked(pos, bioFwdE, bioLenE);
                    }
                } else {
                    born4 = !bioBirthBlocked(pos, bioFwdE, bioLenE);
                }
            }
            if(!born4){
                if(waterHit4){
                    // 水内但格满: 不出生(归还配额, 下帧重试 — 格子随kill释放)
                    if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                    return;
                }
                if(uWaterMaskActive > 0.5){
                    float2 xyF4;
                    if(fishBirthWaterSample(xyF4)){
                        // #2079 fallback出生z同样限带(半域均匀=全网格z,
                        // bug①的fallback路径)
                        pos.z = fishSpawnZBand(
                            fishCellZ(e.posShape.z,
                                      (uBioGridMax.z - uBioGridMin.z) * 0.5),
                            ceE, seE);
                        // 场点=屏幕px → 平面xy(保持z逆映射)
                        pos.xy = float2(xyF4.x,
                                        fishPlaneY(xyF4.y, pos.z, ceE, seE));
                        if(bioBirthBlocked(pos, bioFwdE, bioLenE)){
                            if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                            return;
                        }
                    } else {
                        if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                        return;
                    }
                } else {
                    // 无mask: 极端全败(格满, 概率~1e-6) → 下帧重试
                    if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                    return;
                }
            }
        }
        // 底部(mode2)/逆风侧(mode3)出生同样限制在水面mask内:
        // mode2: 出生盒(图内下1/3)内重投≤6次到水内 (mask激活即启用 — 盒内
        //        无水时重投全败→不出生)
        // mode3: 出生盒在图外(水面mask=0, 盒内rejection必败) → 出生域改为
        //        图内水域随机采样≤8次 (水mask激活图内必有水域)
        // 洄游群(variant9)与mode3同门 — 单向洄游的鱼必须出生在图内
        //        水域(图外出生=顺流穿越整图前半无水区=岸上行军观感)
        // mode2/mode3重投全败→**不出生**(归还配额return, 下帧重试) —
        // 图内随机点仍可能落在岸上; 弹出的freeList槽由帧首
        // defrag全量重建自愈, 零泄漏。
        // mode0全图/mode1顶部出生同样受rejection约束: 0/1/2共用本分支
        // (出生盒重投≤6→盒内无水时fishBirthWaterSample两级水域采样
        // fallback(与mode3同源)→bio复检→全败不出生归还配额) — 出生分布
        // 优先尊重发射盒, 盒整体旱区时fallback水域保活, 活动域由
        // cs_physics水域约束接管。
        // mode5(全屏/FS系统)并入出生分支但豁免mask水验(#2225: 全屏鱼不受
        // 水面mask范围约束 — 全屏盒=发射盒均匀网格出生, 岸上/图外均可;
        // mask仍同步到FS供渲染效果, 出生/物理约束侧 wmSp5=false 旁路)。
        else if(fishModeS == 0 || fishModeS == 1 || fishModeS == 2 || fishModeS == 5){
            // #2225 本分支mask有效性(全屏mode5=false)
            bool wmSp5 = (uWaterMaskActive > 0.5) && (fishModeS != 5);
            // 出生点=生物网格64×64×64随机格
            // (纯世界系, 与视角参数零相关 — 侧视下水深z轴贴屏幕竖直, 固定
            // 平面带会横线出生)。域盒: mode0/5=全网格64³, mode1/2=发射盒
            // xy域×全z层(顶/底带语义保留)。
            // mask激活=实心0.99水域rejection; 全败走场
            // fallback。水命中过但格满=重生期瞬态→不出生下帧重试(杜绝fallback
            // 偏移到域外水域); 域内全旱(零水命中)才fallback水域保活。
            float3 domLo2 = uBioGridMin, domHi2 = uBioGridMax;
            if(fishModeS == 1 || fishModeS == 2){
                domLo2.xy = e.posShape.xy - emitters[em].sizeDir.xy * 0.5;
                domHi2.xy = e.posShape.xy + emitters[em].sizeDir.xy * 0.5;
            }
            bool born2 = false, waterHit2 = false;
            // #2210 水流源头出生: 水流激活(海洋+flow>0, uFlowSpawn模>0)时
            // 新鱼从源边带进入(生态循环: 顺流出图销毁→源头补发) — 出生点=
            // fishFlowSrcSample(源带随机+场收缩+实心复检); 格满→归还配额
            // 下帧重试(源带鱼顶流游散后释放, 不fallback保源头语义); 带内
            // 无水(源边全旱)→走下方原盒采样/fallback全域保活。z=域心带
            // 随机(与fallback路径同式)。
            {
                float2 xySrc6;
                if(wmSp5 && fishFlowSrcSample(xySrc6)){
                    pos.z = fishSpawnZBand(
                        fishCellZ(e.posShape.z,
                                  (uBioGridMax.z - uBioGridMin.z) * 0.5),
                        ceE, seE);
                    // 源点=屏幕px → 平面xy(保持z逆映射)
                    pos.xy = float2(xySrc6.x,
                                    fishPlaneY(xySrc6.y, pos.z, ceE, seE));
                    if(bioBirthBlocked(pos, bioFwdE, bioLenE)){
                        if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                        return;
                    }
                    born2 = true;
                }
            }
            for(int t2 = 0; t2 < 9 && !born2; t2++){
                if(!fishGridSpawn(domLo2, domHi2, pos)) continue;
                if(wmSp5){
                    // #2079 出生z限带(先钳后查): fishGridSpawn z域=全nz层
                    // 均匀, 投影水检查(y,z)等值线自由度放行→等值线远端出生
                    // (z=−255实锤)=3D出池, 航点带拉回浪费~10s/条
                    pos.z = fishSpawnZBand(pos.z, ceE, seE);
                    // 出生判定=屏幕域(视投影; 出生平面点3D含z)
                    if(waterMaskAt(fishScrXY(pos, ceE, seE)) > 0.99){
                        waterHit2 = true;
                        born2 = !bioBirthBlocked(pos, bioFwdE, bioLenE);
                    }
                } else {
                    born2 = !bioBirthBlocked(pos, bioFwdE, bioLenE);
                }
            }
            if(!born2){
                if(waterHit2){
                    // 水内但格满: 不出生(下帧重试, 格子随kill释放)
                    if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                    return;
                }
                if(wmSp5){
                    // 域内9试零水命中(域整体旱区/图外) → 图内水域
                    // 采样保活(出生点偏移域, 鱼被图边软域约束回水域)
                    float2 xyF2;
                    if(fishBirthWaterSample(xyF2)){
                        // #2079 fallback出生z同样限带(半域均匀=全网格z,
                        // bug①的fallback路径)
                        pos.z = fishSpawnZBand(
                            fishCellZ(e.posShape.z,
                                      (uBioGridMax.z - uBioGridMin.z) * 0.5),
                            ceE, seE);
                        // 场点=屏幕px → 平面xy(保持z逆映射)
                        pos.xy = float2(xyF2.x,
                                        fishPlaneY(xyF2.y, pos.z, ceE, seE));
                        if(bioBirthBlocked(pos, bioFwdE, bioLenE)){
                            if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                            return;
                        }
                    } else {
                        if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                        return;
                    }
                } else {
                    // 无mask: 格满极端(概率~1e-6) → 下帧重试
                    if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                    return;
                }
            }
        }
        else if(fishModeS == 3){
            // 洄游流出生z同走生物网格随机格 — 带域=物理z钳单源
            // (±max(|sz.z|,176), cs_physics R12同式), 世界系与视角无关。
            pos.z = fishCellZ(e.posShape.z, max(abs(emitters[em].sizeDir.z), 176.0));
            if(uWaterMaskActive > 0.5){
                // 采样域=水面线框矩形(图片显示区) — 全屏均匀采样在图片
                // 占屏比例小时8试全败率高, fallback图中心±随机会让大量
                // 鱼出生在岸上/图外, 沿风向乱穿=不遵水道; 矩形域内采样
                // 命中率≈水域占比(~40%), 8试全败率≈1%。
                // 采样域=mask矩形鱼域坐标(uFishMaskRect单源) —
                // 世界域center换算在缩放/图心偏移下会错位。两模式
                // 统一: 矩形心=鱼域坐标, 全宽高=2×半宽高。
                // 两级阈值循环提取为fishBirthWaterSample共用
                // (mode2全败fallback同源; 行为等价: 0.72首级+0.5降级+z独立采样)
                float2 xyW3;
                // #2210 水流源头出生优先(洄游鱼=顺流生态循环主体):
                // 命中→出生点=源带; 源带全旱/未激活→原全域水域采样
                if(fishFlowSrcSample(xyW3)){
                    pos.z = fishCellZ(e.posShape.z, max(abs(emitters[em].sizeDir.z), 176.0));
                    // 场点=屏幕px → 平面xy(保持z逆映射)
                    pos.xy = float2(xyW3.x,
                                    fishPlaneY(xyW3.y, pos.z, ceE, seE));
                    if(bioBirthBlocked(pos, bioFwdE, bioLenE)){
                        if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                        return;
                    }
                } else if(fishBirthWaterSample(xyW3)){
                    pos.z = fishCellZ(e.posShape.z, max(abs(emitters[em].sizeDir.z), 176.0));
                    // 场点=屏幕px → 平面xy(保持z逆映射)
                    pos.xy = float2(xyW3.x,
                                    fishPlaneY(xyW3.y, pos.z, ceE, seE));
                    // 满格重投 — 域全域两级采样后bio仍满(极端拥挤)→归还
                    // 配额下帧重试(出生点水内已保证, 仅让位网格)
                    if(bioBirthBlocked(pos, bioFwdE, bioLenE)){
                        if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                        return;
                    }
                } else {
                    if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                    return;
                }
            }
        }
        // 朝向初值=0(头朝-Z正前方, 与飞鸟/昆虫一致); yaw由CS状态机管理,
        // 首帧大角差立即贴合速度方向 — 出生零瞬跳
        iyv = 0.0;
    }
