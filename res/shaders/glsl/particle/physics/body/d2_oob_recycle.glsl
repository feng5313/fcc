// ============================================================================
// [cs_physics·body/d2_oob_recycle.glsl] 越界回收判定: 通用bounds/烟花图内钳制/飞鸟逆风侧出口判据/昆虫·鱼固定位置豁免/鱼mask整鱼出图平滑消散
// 管线位置: main()体 | 源: 原cs_physics.glsl L6930-L7039 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================
    // (窗口边界碰撞已移除 — 粒子飞出后由bounds回收)

    // === 回收死亡/越界粒子 ===
    // 烟花: 死亡延迟入栈 (防同帧复用丢槽); 子粒子出图片则 OOB 回收
    bool oob=pos.x<uBoundsMin.x||pos.x>uBoundsMax.x||pos.y<uBoundsMin.y||pos.y>uBoundsMax.y||pos.z<uBoundsMin.z||pos.z>uBoundsMax.z;
    if(type==13u){
        float halfW = uCollision.w * 0.5;
        float halfH = uCollision2.x * 0.5;
        float phaseFw = p.extra.w;
        if(phaseFw < 0.5 || phaseFw >= 2.9){
            // 壳弹/配额占位: 钳在图片内, 不 OOB 杀
            pos.x = clamp(pos.x, -halfW + 2.0, halfW - 2.0);
            pos.y = clamp(pos.y, -halfH + 2.0, halfH - 2.0);
            oob = false;
        } else {
            // 爆星/曳尾/crackle: 飞出图片即回收
            oob = (pos.x < -halfW || pos.x > halfW || pos.y < -halfH || pos.y > halfH);
        }
    }
    // 飞鸟逆风侧: 出生与销毁都在图片外部 (#1749R9风主)
    // 仅查前进方向出口: pos·dir - r > 图片半宽+60px 才杀 (bbox全出图+裕量);
    // 入口侧图外出生的鸟不受误杀(鸟不回头)。图片半宽=出生盒几何反推:
    // 盒心=ox∓(sw/2+band/2), ox=图片中心=粒子原点 → halfW=|posShape.x|-sizeDir.x/2
    // (uCollision.w=窗口宽, ImageArea/缩放下≠图片宽, 曾致图内误杀)。
    if(type==5u){
        int emIdOob = int(p.extra.y);
        int emModeOob = 0;
        if(emIdOob >= 0 && emIdOob < uEmitterWindCount)
            emModeOob = int(emitters[emIdOob].extraParams.x + 0.5);
        if(emModeOob==3){
            float halfW3 = uCollision.w * 0.5;
            float dirXO = 1.0;
            if(emIdOob >= 0 && emIdOob < uEmitterWindCount){
                float hw3 = abs(emitters[emIdOob].posShape.x)
                          - emitters[emIdOob].sizeDir.x * 0.5;
                if(hw3 > 60.0) halfW3 = hw3;            // 出生盒几何反推图片半宽
                float dcx3 = emitters[emIdOob].dirCone.x;
                if(abs(dcx3) > 0.01) dirXO = sign(dcx3);
            }
            float rB = abs(p.posSize.w);
            oob = (pos.x * dirXO - rB > halfW3 + 60.0);
        }
        // #1696: 固定位置模式 — 飞行活动范围=发射圆盘(CS上方已钳制),
        // 禁用屏幕bounds回收(圆盘可能大部分在图外, 否则圆盘边缘的鸟被误杀)
        if(emModeOob==4) oob = false;
    }
    // #1696: 昆虫固定位置模式 — 同飞鸟: 圆盘可能延伸图外, 禁用屏幕bounds回收
    // #1699: 鱼群固定位置(水下域)同理 — 圆盘/水域边界由游泳块钳制, 不按屏幕bounds误杀
    // #1778(风主#8346需求4"图片边界不得阻挡鱼游动"): 鱼群逆风侧(mode3)同样
    // 豁免 — mode3有自身恒向wrap(halfDiag3+120>窗口半宽), 但旧oob窗口边界
    // 先于wrap杀鱼: wrap线恒在窗口外(对角半长≥内接矩形) → wrap是死代码,
    // 鱼出窗口即消失=被边界"阻挡"。豁免后生命周期完全由wrap传送循环接管。
    // #1778R8c(风主#8366钦定"鱼整体出图就应该销毁, 不是触碰边界"): mode3鱼
    // 中心出图片矩形且超出鱼渲染半长=整鱼离开图片 → 立即回收; 贴边/触边鱼
    // 不受影响。出图销毁线恒在wrap传送线内侧 → R7恒向wrap成死代码自然失效
    // (dump实锤: 出图鱼在图外岸区贴图片边缘持续上游y=2→241, 即"游出水面
    // mask"观感成分)。判框与maskLocal19同源(含旋转mask分支)。
    // #1800(风主#8413-5"此逻辑要对所有模式起效果"): mask激活时整鱼出图销毁
    // 扩展到全部鱼模式 — 配套waterAt3图外贴边放行(图边/与图边
    // 重叠的mask边不阻挡, 鱼不改速度方向穿出), 出图即销毁不滞留图外(R16曾以
    // "图外=陆"硬边界防桌面巡游, 现由本销毁根治)。
    // #1800回归修复(风主#8413-7"小鱼群/大鱼群/鲑鱼群群游失效"): 全模式销毁
    // 废除 — mode4固定位置圆盘(默认半径0.5=半域)锚点/编队槽位**合法活动区
    // 本就伸出图外**(#1696豁免语义: 圆盘可大部分在图外), mode0/1/2鱼沿水贴
    // 边穿出即被销毁=群持续流血失员 → 群游观感整体失效。恢复mode3/洄游群
    // 专属销毁(恒向穿越生命周期)与非mode3的原有豁免/屏幕bounds回收; 图边
    // 放行(waterAt3贴边求值)保留 — 鱼不再被图边阻挡, 但不因出图即死。
    if(type==16u || type==6u){
        int emIdOobI = int(p.extra.y);
        int emModeOobI = 0;
        if(emIdOobI >= 0 && emIdOobI < uEmitterWindCount)
            emModeOobI = int(emitters[emIdOobI].extraParams.x + 0.5);
        int fsvOob6 = (type==6u) ? clamp(int(shapeParam + 0.5), 0, 9) : 0;
        // #1800(风主#8413-1): 洄游群(fsv9)有效模式≡mode3 — oob生命周期同源
        // (mask激活=整鱼出图销毁, 无mask=豁免屏幕bounds回收由wrap接管)
        // #1873 鱼缸: 判定用原始shapeParam(变体0-15), 动态变体10-15不误判
        // 洄游群(否则被豁免屏幕bounds回收永不回收); fsvOob6仍钳9供spS6索引
        // #1873R3: 动态类型own-domain v9=真实物种豁免洄游映射 — 否则
        // 水面mask激活时动态鱼被mask oob销毁(违反"鱼缸不受水面mask限制")
        int fishModeOob6 = (int(shapeParam + 0.5) == 9 && !aliasP) ? 3 : emModeOobI;
        if(type==6u && uWaterMaskActive > 0.5 && fishModeOob6==3){
            // #1778R19: 判框=mask矩形鱼域坐标(uFishMaskRect单源, maskLocal19
            // 同源) — 旧世界域fx=pos+W/2换算仅"图居中+RT==AABB"时
            // 成立(R13的"世界域修复"实为center==W/2时±W/2相消的意外成立),
            // 缩放即错位(图心偏移+RT封顶/量化)。
            vec2 rH19;
            vec2 l19 = maskLocal19(pos.xy, rH19);
            float spS6[10] = float[10](1.00,3.00,5.00,5.00,4.00,1.00,
                                       3.00,5.00,4.00,4.00);
            float pxS6 = max(screenScale, 0.05);
            float rF6 = size * spS6[fsvOob6] * 1.75 * pxS6 * 0.5; // 渲染半长
            // #1778R18居中式判框保留: 整鱼出图(中心超出半宽+渲染半长);
            // R19后鱼域恒为矩形心原点 → 两分支统一为居中式(旧uvLocal左上
            // 原点形式随旧fx6换算一并废除)
            oob = (abs(l19.x) > rH19.x + rF6
                || abs(l19.y) > rH19.y + rF6);
            // #1805(风主#8419"跳变"根治): 出图销毁平滑收尾 — 旧"出图即life=0
            // 瞬移消失": 侧缘出口的销毁线(x=图缘+半长)落在图片与屏幕间的桌面
            // 背景带内**可见** → 满尺寸鱼一帧消失=大小跳变。改岸线阻挡消散同款
            // (L2486): 出图鱼life钳0.66随dt衰减 → VS deathScale 0.66s平滑缩没
            // (与出生1px渐入对称), R8x消亡鱼速度衰减(4/s冻结)同步接管; life≤0
            // 走真死路径(配额归还/freeList/alive账目全不变)。衰减期oob持续
            // 成立(鱼继续远离), min幂等; 仅鱼mask销毁路径平滑, 通用bounds回收
            // (图外恒屏外不可见)/烟花/飞鸟路径语义不变。
            if(oob){
                life = min(life, 0.66);
                oob = false;   // 不瞬杀, 由life自然衰减至0回收
            }
        } else if(fishModeOob6==4 || fishModeOob6==3) oob = false;
    }
