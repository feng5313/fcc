// ============================================================================
// [cs_physics·body/d2_oob_recycle.hlsl] 越界回收判定: 通用bounds/烟花图内钳制/飞鸟逆风侧出口判据/昆虫·鱼固定位置豁免/鱼mask整鱼出图平滑消散
// (DX11译自 glsl/particle/physics/body/d2_oob_recycle.glsl)
// 管线位置: main()体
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
    // 飞鸟逆风侧: 出生与销毁都在图片外部
    // 仅查前进方向出口: pos·dir - r > 图片半宽+60px 才杀 (bbox全出图+裕量);
    // 入口侧图外出生的鸟不受误杀(鸟不回头)。图片半宽=出生盒几何反推:
    // 盒心=ox∓(sw/2+band/2), ox=图片中心=粒子原点 → halfW=|posShape.x|-sizeDir.x/2
    // (uCollision.w=窗口宽, ImageArea/缩放下≠图片宽, 曾致图内误杀)。
    if(type==5u){
        int emIdOob = int(p.extra.y);
        int emModeOob = 0;
        if(emIdOob >= 0 && emIdOob < uEmitterWindCount)
            emModeOob = int(emitters[emIdOob].extraParams.x + 0.5);
        // 横穿种(#10592): 大雁3/白鹤4/火烈鸟9 全图模式 — 同mode3
        // (椋鸟7不横穿#2327 — 走通用屏幕bounds回收, 群槽位在活动域内)
        // 前进出口判据(方向=extra.w出生批方向; 图片半宽=uBounds世界域,
        // 出生盒几何反推在mode0全图盒下不适用); 入口侧不杀(鸟不回头)。
        int bsvOob5 = clamp(int(shapeParam + 0.5), 0, 9);
        bool crossOob5 = (emModeOob == 0 && (bsvOob5 == 3 || bsvOob5 == 4
                                            || bsvOob5 == 9));
        if(emModeOob==3 || crossOob5){
            float halfW3 = uCollision.w * 0.5;
            float dirXO = 1.0;
            if(crossOob5){
                // 图片半宽=uImgContent.z(内容域矩形宽, 居中世界系) —
                // uBounds=屏幕世界域(≫图片), 用它会飞出图一倍才死
                halfW3 = (uImgContent.z > 1.0) ? uImgContent.z * 0.5
                                               : uBoundsMax.x;
                dirXO = (p.extra.w < 0.0) ? -1.0 : 1.0;
            } else if(emIdOob >= 0 && emIdOob < uEmitterWindCount){
                float hw3 = abs(emitters[emIdOob].posShape.x)
                          - emitters[emIdOob].sizeDir.x * 0.5;
                if(hw3 > 60.0) halfW3 = hw3;            // 出生盒几何反推图片半宽
                float dcx3 = emitters[emIdOob].dirCone.x;
                if(abs(dcx3) > 0.01) dirXO = sign(dcx3);
            }
            float rB = abs(p.posSize.w);
            // 出图销毁落地: 前进出口即life清零(d3统一死亡回收, 配额归还/
            // freeList入栈全链路不变) — 历史上本块的oob布尔无消费者(死代码,
            // mode3鸟实际靠寿命到期, 与"出图销毁"语义不符); 仅type5精确
            // 前进出口路径落地, 通用bounds回收保持历史行为不动。
            if(pos.x * dirXO - rB > halfW3 + 60.0) life = 0.0;
        }
        // 固定位置模式 — 飞行活动范围=发射圆盘(CS上方已钳制),
        // 禁用屏幕bounds回收(圆盘可能大部分在图外, 否则圆盘边缘的鸟被误杀)
        if(emModeOob==4) oob = false;
        // 椋鸟7出图销毁(风主钦定#10928+本轮判词): 整鸟完全出图(中心越过图片
        // 边缘+身半径)→life=0即时销毁(d3路径: 格槽释放/配额归还/freeList全不
        // 变); 半出图允许游走(#10928), 通用屏幕bounds回收兜底。
        // v18h: FS实例uImgContent恒空 — 旧768x416回退盒=按图片尺寸隐形屠杀
        // 全屏群(实测均衡~3300只震荡); FS回退=世界盒半宽(全屏语义=出屏才销毁)
        if(emModeOob == 0 && bsvOob5 == 7){
            float2 imgH7d = (uImgContent.z > 1.0)
                ? float2(uImgContent.z, uImgContent.w) * 0.5
                : float2(abs(uBoundsMax.x - uBoundsMin.x) * 0.5,
                         abs(uBoundsMax.y - uBoundsMin.y) * 0.5);
            float rB7d = abs(p.posSize.w);
            if(abs(pos.x) > imgH7d.x + rB7d || abs(pos.y) > imgH7d.y + rB7d)
                life = 0.0;
        }
    }
    // #12360 器物/碎片出图销毁(风主令: "出图/全屏模式出屏幕则销毁") —
    // behavior18静态mesh域(器物18/碎片19/导入模型同域)漂浮物漂出图片
    // 矩形即销毁(中心+半径全出图, 椋鸟7同款; FS实例uImgContent空→回退
    // 世界盒=出屏才销毁)。摆放固定位置(emitShift.w=4)静物豁免(钉定
    // 构图永不漂移)。通用屏幕bounds回收保持兜底。
    if(type == 18u){
        int emIdAr = int(p.extra.y);
        int emModeAr = 0;
        if(emIdAr >= 0 && emIdAr < uEmitterWindCount)
            emModeAr = int(emitters[emIdAr].emitShift.w + 0.5);
        // #12366 出生保护0.6s: mode1顶部出生带在图片外上方(发射盒语义,
        // 与叶族图顶飘入同源) — 无保护则出生帧即判出图销毁="发射率30
        // 实际<1"根因(生1死1循环); 下落到图内~0.15s, 0.6s裕量。
        float ageAr = max(initLife - life, 0.0);
        if(emModeAr != 4 && ageAr > 0.6){
            float2 imgHAr = (uImgContent.z > 1.0)
                ? float2(uImgContent.z, uImgContent.w) * 0.5
                : float2(abs(uBoundsMax.x - uBoundsMin.x) * 0.5,
                         abs(uBoundsMax.y - uBoundsMin.y) * 0.5);
            float rAr = abs(p.posSize.w);
            if(abs(pos.x) > imgHAr.x + rAr || abs(pos.y) > imgHAr.y + rAr)
                life = 0.0;
        }
    }
    // 昆虫固定位置模式 — 同飞鸟: 圆盘可能延伸图外, 禁用屏幕bounds回收
    // 鱼群固定位置(水下域)同理 — 圆盘/水域边界由游泳块钳制, 不按屏幕bounds误杀
    // 鱼群逆风侧(mode3)同样豁免屏幕bounds回收 — mode3有自身恒向wrap,
    // 生命周期完全由wrap传送循环接管。
    // mode3鱼中心出图片矩形且超出鱼渲染半长=整鱼离开图片 → 立即回收;
    // 贴边/触边鱼不受影响。判框与maskLocal19同源(含旋转mask分支)。
    // 洄游群(mode3)与固定位置/逆风侧鱼不做出图即销毁(锚点/编队槽位
    // 合法活动区可在图外, 沿水贴边穿出即销毁会让群持续失员);
    // 图边放行(waterAt3贴边求值)保留 — 鱼不被图边阻挡, 但不因出图即死。
    if(type==16u || type==6u){
        int emIdOobI = int(p.extra.y);
        int emModeOobI = 0;
        if(emIdOobI >= 0 && emIdOobI < uEmitterWindCount)
            emModeOobI = int(emitters[emIdOobI].extraParams.x + 0.5);
        int fsvOob6 = (type==6u) ? clamp(int(shapeParam + 0.5), 0, 9) : 0;
        // 洄游群(fsv9)有效模式≡mode3 — oob生命周期同源
        // (mask激活=整鱼出图销毁, 无mask=豁免屏幕bounds回收由wrap接管)
        // 鱼缸: 判定用原始shapeParam(变体0-15), 动态变体10-15不误判
        // 洄游群(否则被豁免屏幕bounds回收永不回收); fsvOob6仍钳9供spS6索引
        // 动态类型own-domain v9=真实物种豁免洄游映射 — 否则
        // 水面mask激活时动态鱼被mask oob销毁(违反"鱼缸不受水面mask限制")
        int fishModeOob6 = (int(shapeParam + 0.5) == 9 && !aliasP) ? 3 : emModeOobI;
        if(type==6u && uWaterMaskActive > 0.5 && fishModeOob6==3){
            // 判框=mask矩形屏幕域(uFishMaskRect单源, maskLocal19同源) —
            // 输入=视投影屏幕px(fishScrXY, 与渲染所见一致; Δ=0恒等);
            // 世界域fx=pos+W/2换算仅"图居中+RT==AABB"时成立, 缩放即错位。
            float2 rH19;
            float2 l19 = maskLocal19(
                fishScrXY(pos, fishViewCe, fishViewSe), rH19);
            // GL: float spS6[10]=float[10](...) → HLSL数组初始化列表
            float spS6[10] = {1.00,3.00,5.00,5.00,4.00,1.00,
                              3.00,5.00,4.00,4.00};
            float pxS6 = max(screenScale, 0.05);
            float rF6 = size * spS6[fsvOob6] * 1.75 * pxS6 * 0.5; // 渲染半长
            // 居中式判框: 整鱼出图(中心超出半宽+渲染半长);
            // 鱼域恒为矩形心原点, 统一为居中式
            oob = (abs(l19.x) > rH19.x + rF6
                || abs(l19.y) > rH19.y + rF6);
            // 出图销毁平滑收尾 — 直接"出图即life=0瞬移消失":
            // 侧缘出口的销毁线(x=图缘+半长)落在图片与屏幕间的桌面
            // 背景带内**可见** → 满尺寸鱼一帧消失=大小跳变。改岸线阻挡消散同款
            // (L2486): 出图鱼life钳0.66随dt衰减 → VS deathScale 0.66s平滑缩没
            // (与出生1px渐入对称), 消亡鱼速度衰减(4/s冻结)同步接管; life≤0
            // 走真死路径(配额归还/freeList/alive账目全不变)。衰减期oob持续
            // 成立(鱼继续远离), min幂等; 仅鱼mask销毁路径平滑, 通用bounds回收
            // (图外恒屏外不可见)/烟花/飞鸟路径语义不变。
            if(oob){
                life = min(life, 0.66);
                oob = false;   // 不瞬杀, 由life自然衰减至0回收
            }
        } else if(fishModeOob6==4 || fishModeOob6==3) oob = false;
    }
