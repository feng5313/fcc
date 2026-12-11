// ============================================================================
// vs_type_deform.hlsl (fish) — @LUA_INJECT:vs_type_deform 注入体片段 (HLSL)
// 本文件非独立编译单元: 由 extensions/fish/fish.lua 读取本文件 + bake
// 占位符后经 shader.set_inject(hook=vs_type_deform, id=fish) 整行替换
// 宿主 res/shaders/hlsl/particle/vs_particle_mesh.hlsl 中的标记行
// `// @LUA_INJECT:vs_type_deform` (对应GLSL版 inject/fish/vs_type_deform.glsl;
// 与inject/vs_type_deform.hlsl(报纸)共用同一宿主标记行, 运行期按id区分注入)。
// 作用域(宿主main局部): type(uint)/mpos,mnor,mnorTrue(float3)/muv/
// fvidx(int)/seed,seedN/pitch,roll/size/pVel/splashW/particleData(t0)/base/
// meshInfo(t5 int4)/ti/vMeshPos(static float3)/emitters(t3)/
// uEmitterWindCount/uTime + tankAnim(lua前导声明)。
// 占位符: __NV__=变体数(NSPEC) — fish.lua bake() 替换。
// 语法验证: temp/hlslC_inj_fish_vs.hlsl harness (fxc vs_5_0 0错误)。
// ============================================================================
// === #1822 lua注入: 鱼缸侧视鱼自绘动画(几何驱动, uvRaw 网格) — VS每帧GPU执行 ===
// (#2020 模板外置: 源出 extensions/fish/fish.lua VS_BODY, fish.lua 读取本文件
//  + bake 占位符后经 shader.set_inject(hook=vs_type_deform, id=fish) 提交)
// 守卫: type==6u(vs内已按uBehaviorAlias重映射 → 动态17命中) &&
//       meshInfo[ti].w==1(uvRaw → 内置type6鱼mesh非uvRaw被天然排除)。
// 作用域: type/mpos/mnor/muv/fvidx/ti/meshInfo/seed/pitch/roll/size/pVel/
//         splashW/pdF(base+N)/uTime  (t0=Pool128结构化SRV,pdF为宿主访问器)
// 几何域: 头=-Z 尾=+Z, X=左右侧扁, Y=背腹(归一化全长 fitLength=0.432)
// 占位符: __NV__=变体数(NSPEC) — fish.lua bake() 替换
if(type==6u && meshInfo[ti].w == 1 && fvidx >= 0 && fvidx < __NV__){
    // 物种动画参数(索引=own-domain变体号; 与发射器索引解耦)
    int spV = fvidx;
    float4 aP0 = tankAnim[spV*8+0];   // swimHz, sway, pectHz, tailZ
    float4 aP1 = tankAnim[spV*8+1];   // pectZ0, pectZ1, pectX, zMin(吻端)
    float4 aP2 = tankAnim[spV*8+2];   // zMax(尾端), bodyHalfW, sizeK, soft(柔软度)
    float4 aP3 = tankAnim[spV*8+3];   // #8774眼: eyeZ, eyeY, eyeAbsX, eyeR(0=无)
    float4 aP4 = tankAnim[spV*8+4];   // #8774: 背轮廓y, 腹轮廓y, 须窗口z, 须开关
    float4 aP5 = tankAnim[spV*8+5];   // #8774六改: bodyStiff, filOn, filZ0, filZ1
    float4 aP6 = tankAnim[spV*8+6];   // #8774六改: filY0, filY1, filX, 0
    float4 aP7 = tankAnim[spV*8+7];   // #2034腹鳍: pelvZ0, pelvZ1, pelvX, pelvY1
    // ⓪ 资产背向(#8854实证): fbx鱼背=+Y与引擎约定一致(头-Z尾+Z背腹Y, 全模
    //   型渲染+侧视肚皮朝上反推双实证) — 零翻转直用。俯视见背由VS mesh终角
    //   Rx(+θ)承载(背+Y→+Z朝相机); #8769"俯视见肚"根因=旧版mesh终角Rx(-θ)
    //   取反(引擎9d2ff07a8已删), 本扩展Rz(180°)补丁为误诊(背-Y错判), 实测
    //   侧视肚皮朝上已撤。
    // ⓪ morph域对齐(#1873引擎修复): vs_particle_mesh kFishScale内置物种morph
    //   已加 meshInfo[ti].w==0 门控 — uvRaw外部mesh(fbx原生几何, fitLength
    //   归一化自持真实比例)不再被叠内置鲑鱼(0.92,1.05,1.85)标定拉伸。
    //   本mesh全长=fitLength原生0.432, 下方anim阈值(computeAnim原生AABB)天然
    //   对齐, 零补偿零fsScale。(R5"上传端fsScale预除+morph还原"方案随门控
    //   作废 — 引擎侧正确性优先, 扩展零适配)
    // ⓪b 物种尺寸×用户倍率(#8767/#8769"大小参数无效"根治): 物种标定sizeK
    //   (cm×worldH/150/2.271)为基准(注入表, 发射器无关); 用户倍率=emitter
    //   sizeOverride**实时读**SSBO(lifeParams.z=面板滑条当前值, 与cs_emit
    //   出生psize同源字段) — 旧版读出生快照posSize.w, 粒子永生(life 1e5)
    //   →滑条只影响永不发生的再出生=滑条全然无效根因。
    //   倍率域0.2..15.0=面板滑条量程2..150全量程可用; ±14%方差(seedN静态
    //   hash, per-particle稳定不闪); 旧档cm基准残留由watchdog模式匹配迁移
    float szLive = size;
    int emIdV = (int)pdF(base+21);
    if(emIdV >= 0 && emIdV < uEmitterWindCount)
        szLive = emitters[emIdV].lifeParams.z;
    size = aP2.z * (0.86 + 0.28 * frac(seedN * 7.31))
         * clamp(szLive / 10.0, 0.0, 15.0);
    // ★#2034鳍掩码通道(尾鳍穿模根治): vMeshPos对uvRaw(w==1)本未初始化(引擎
    // 仅内置w==0赋值; FS消费端isBodyU/fsv==2门控=零冲突) — 挪用为鱼缸鱼的
    // 鳍域哨兵: 鳍域顶点(③胸/③b腹/④背腹尾膜/⑥须/⑥b丝)vMeshPos.z+10;
    // FS深背面剔除对鳍域豁免(内置鱼isBodyU"鳍尾永不剔"同语义) — 转弯bend
    // 0.95rad(54°)+摆尾波斜率叠加后鳍面法线n·toCam可达-0.81~-0.99, -0.75
    // 阈值误剔弯曲鳍朝相机的凹面(法线背向)=零色+写深挡住后方凸面=穿模洞。
    vMeshPos = mpos;
    // 摆尾/胸鳍/转弯弯曲(①③)在鱼群VS(引擎统一承载); 本注入点保留④鳍膜
    // 流波(#2017恢复, 消费引擎同源体波量)/⑤眼/⑥须/⑥b丝用的相位和包络.
    // ⓪c per-emitter vfxB摆尾幅度(乘法语义, 1.0=物种标定)/vfxA锁定Hz
    //   (#8724面板滑条实效化 — 与内置type6锁定制(extraParams.z>0.5)同门控;
    //    混物种单发射器=幅度倍率全局乘, 物种相对节律保持)
    //   ★频率(effHzV)与幅度(effSwayV)分离: vfxB只乘幅度, 禁碰频率
    //    (R7教训: 误把倍率乘进频率再喂swayT → 尾摆角×swimHz≈90°=鱼体撕裂)
    float effHzV = aP0.x;
    float effSwayV = aP0.y;
    {
        if(emIdV >= 0 && emIdV < uEmitterWindCount){
            effSwayV *= clamp(emitters[emIdV].velParams.y, 0.0, 1.5);
            if(emitters[emIdV].extraParams.z > 0.5)
                effHzV = emitters[emIdV].velParams.w;
        }
    }
    float swimPhT = pdF(base+23);      // CS swimPhase累加器
    float beatET  = clamp(pdF(base+9), 0.0, 1.9);
    // 摆幅包络: 悬停微摆(45%底幅=风主"低速时微微摆动"可见级) / 巡航全幅 /
    // 冲刺急转大幅摆尾。beatET已经CS端EMA低通(#1873R7 cs_physics), 此包络
    // 不再有速度噪声呼吸(旧0.12底幅=低速几乎静止+噪声呼吸=跳变观感)
    // #1873R10(风主#8808"掉头必须大幅摆尾"): 增强段映射拉开 — 满
    // 档beatE=1.9=×2.0巡航全幅(尾端横摆=真实C-escape身体大弯量级);
    // 1.05起smoothstep渐入, 悬停底幅0.45零扰动。
    // ★R18k(风主"兰寿游动摆尾幅度太大, 应只比idle大80%"): 巡航端点
    // 1.0→0.81 — 游动/idle幅度比=0.81/0.45=精确1.8倍(全局生物语义:
    // 鱼慢游vs悬停摆幅差本就有限, 机动爆发由冲刺段×2.0承载)。
    // ★v25(风主"idle只微摆尾,游动身体一起摆"): idle底幅0.45→0.16 —
    // 尾尖横摆≈0.9%体长=微微摆尾, 前体(12%剖面)≈0.1%体长=不可见身体静;
    // 巡航0.81/R18k比例保留, 爆发×2.0保留(体幅大头由②剖面承载)。
    float envT = lerp(0.16, 0.81, smoothstep(0.12, 1.25, beatET))
               * (1.0 + smoothstep(1.05, 1.90, beatET));
    float swayT = effSwayV * envT;
    float ph0T = swimPhT + frac(seed*0.013)*6.2832;
    // 体长轴参数: t=0(吻端 zMin) .. 1(尾端 zMax) — 上下界非对称(头短尾长)
    float zLo = aP1.w;
    float zHi = aP2.x;
    float zSp = max(zHi - zLo, 0.01);
    float3 opos = mpos;
    float phSlowT = uTime * 6.2832 * max(effHzV, 0.1) * 0.7
                  + frac(seed * 0.013) * 6.2832;
    // ===== 引擎变形逆还原(窗判定基准) + ④鳍膜流波(#2017回归修复) =====
    // eddfdb5统一化把①体波移交引擎vs_particle_mesh(type==6u块)时误删④且引
    // 擎无对应实现(引擎体波=体轴行波, 鳍膜仅被动跟随) → 尾膜/背鳍/腹鳍柔性
    // 波动整体失效。恢复语义(#8774八改): 鳍膜附加位移=**该处身体摆动的柔性
    // 延伸** — 体波量(ampT4/phT4)按引擎现行公式同源重算(与实际体位移同幅同
    // 相, 仅沿鳍条根→尖sFin滞后水拖; 鳍根sFin=0→wF4=0零撕裂); 柔性系数
    // C(soft)/膜窗(topY/botY/tailZ)消费物种标定表(统一化后无消费的参数复用)。
    //
    // 窗判定基准逆还原(#8774二改铁律"窗口判定与形变分离"统一化后失效根治):
    // 注入点在引擎变形之后, opos已被污染 — ①体波x位移(红斗鱼侧扁半宽
    // aP2.y≈0.01 << 体波尾摆0.01~0.078 → sideMixF/⑥b丝x窗被淹没饱和=膜内
    // 相位乱跳/腹鳍穿模) ②转弯bend弧压缩(重弯尾端Δz达0.1L+会滑动膜窗边界,
    // 读particleData[base+8](引擎消费roll置零仅局部变量, SSBO源未清)取
    // bendA按thB=bendA·t^1.35两次定点逆旋; bendA≈0恒等零开销)。
    // xWin4/zWin4=弯前原位x/z, 本段与⑥b长腹丝窗共用。
    float burstW4 = smoothstep(1.05, 1.70, beatET);
    float effortW4 = lerp(0.35, 1.0, smoothstep(0.15, 0.85, beatET));
    float ampPow4 = lerp(2.40, 1.90, burstW4);
    float aTail4 = lerp(0.18, 0.26, burstW4);
    float swayE4 = 0.85;
    if(emIdV >= 0 && emIdV < uEmitterWindCount)
        swayE4 = clamp(emitters[emIdV].velParams.y, 0.0, 1.5) * 0.85;
    // #2034: 补引擎#2019(风主#9150)摆尾幅度减半×0.5 — 统一化外置时未同步,
    // 逆还原体波2×过减=窗判定坐标残留±半幅呼吸(违背#8774二改"窗口判定与
    // 形变分离"); 同步后xWin4=zWin4=弯前原位精确。
    swayE4 *= 0.5;
    float pedT4 = clamp((0.118358 - zLo) / zSp, 0.0, 1.0);
    float tT4 = clamp((opos.z - zLo) / zSp, 0.0, 1.0);
    float tGn4 = max(0.0, (tT4 - pedT4) / max(1.0 - pedT4, 1e-3));
    // 引擎体波域(rawFish): zLo=-0.216/zSp=0.432(dims实证36物种=±0.216一致)/
    // softV=0.90硬编码/sway=vfxB*0.85; glide(锁定vfxA=0)时引擎不加体波恒等。
    bool glide4 = (effHzV < 0.02);
    float ampT4 = (0.008 + (aTail4 - 0.008) * pow(max(tT4, 1e-4), ampPow4))
                * effortW4 * (swayE4 / 0.85) * zSp;
    float phT4 = ph0T - tT4 * lerp(3.20, 3.80, burstW4) - 0.90 * tGn4 * 0.65;
    float xRaw4 = opos.x;
    if(!glide4) xRaw4 = opos.x - sin(phT4) * ampT4;
    float bendA4 = clamp(pdF(base+8), -1.0, 1.0);
    float dzW4 = opos.z - zLo;
    float tW4 = clamp(dzW4 / zSp, 0.0, 1.0);
    float thW4 = bendA4 * pow(max(tW4, 0.0), 1.35);
    float dzP4 = sin(thW4) * xRaw4 + cos(thW4) * dzW4;
    tW4 = clamp(dzP4 / zSp, 0.0, 1.0);
    thW4 = bendA4 * pow(max(tW4, 0.0), 1.35);
    float cbW4 = cos(thW4), sbW4 = sin(thW4);
    float zWin4 = zLo + sbW4 * xRaw4 + cbW4 * dzW4;
    float xWin4 = cbW4 * xRaw4 - sbW4 * dzW4;
    // --- ③ 胸鳍拍动(#2034回归修复, 风主#9268"胸鳍摆动失效"): 统一化(eddfdb5)
    //     把本扩展per物种胸鳍块移交引擎硬编码窗 — 窗系数=内置霓虹脂鲤标定
    //     (pectZ[-0.130,-0.078]/rootT0.0418/低位y窗y<-0.018), 对36物种fbx实际
    //     鳍几何大量脱靶(dims实测: pectZ跨[-0.151,+0.002]/pectX0.043~0.144/
    //     鳍y中心-0.05~0 → 窄体型种x窗全灭/高位鳍种y窗全灭)。引擎侧已门控为
    //     仅内置mesh生效, 本块恢复per物种窗口拍动: 窗/频率/幅度全取物种标定
    //     (aP1=computeAnim活体AABB, aP0.z=pectHz, aP2.w=soft柔软度), 旋转结构
    //     与引擎内置鱼同构(绕Y前后划+绕Z×0.55上下拍+fold加速贴身+法线同步);
    //     窗判定用逆还原弯前原位xWin4/zWin4(#8774二改铁律)。 ---
    // ★#2585 胸/腹鳍相位倍率连续性: swimPhase回绕周期=2π×21(f5_tail_slots),
    // pectHz/swimHz任意实数倍率在回绕点相位跳变=每尾摆周期一次鳍跳变(与
    // 内置鱼同源bug)。量化到n/21(步长4.8%, 物种节律几乎无损)=分母整除
    // 回绕周期21 → 回绕跳变=相位2π整数倍, 全程连续(③③b共用)。
    float ratioPT = max(round((aP0.z / max(effHzV, 0.1)) * 21.0) / 21.0, 1.0);
    if(aP1.x < 500.0){
        float pxT = max(aP1.z, 1e-4);
        float rootT = min(aP2.y * 1.05 + 0.004, 0.80 * pxT);
        float zwT = smoothstep(aP1.x - 0.009, aP1.x + 0.009, zWin4)
                  * (1.0 - smoothstep(aP1.y - 0.009, aP1.y + 0.009, zWin4));
        float xwT = smoothstep(rootT, rootT + 0.06 * pxT, abs(xWin4));
        float finW = zwT * xwT;
        if(finW > 0.001){
            vMeshPos.z += 10.0;   // #2034鳍哨兵(FS剔除豁免)
            float sideT = (xWin4 >= 0.0) ? 1.0 : -1.0;
            float foldT = smoothstep(0.55, 1.45, beatET);   // 加速贴身
            // 物种胸鳍Hz(pectHz/swimHz钳≥1, #2585量化n/21)+左右反相(交替划水)
            float flT = sin(ph0T * ratioPT
                            + (sideT > 0.0 ? 0.0 : 3.14159));
            // 幅度: soft插值(0=刚鳍小摆1=柔鳍大摆)×速度包络×冲刺贴身衰减
            // ×2(#2034风主钦定: 胸鳍摆动幅度×2, 与引擎内置鱼群2.4同源)
            float pectAmpV = lerp(0.26, 0.55, clamp(aP2.w, 0.0, 1.0)) * 2.4;
            float ampPT = pectAmpV * (0.34 + 0.46 * envT)
                        * lerp(1.0, 0.22, foldT);
            float aR = flT * ampPT;
            float cxC = sideT * rootT;          // 鳍根关节=体侧外缘
            float czC = (aP1.x + aP1.y) * 0.5;  // 鳍窗z中心
            // ★弯后pivot(#2034转弯扭曲根治): 引擎弯在注入前已施加, 直接绕弯前
            // pivot旋转弯后mpos=鳍内剪切扭曲(转弯thB≈0.37rad, 剪切0.01+可见);
            // pivot按其z处弯角(thW4)变换到弯后空间 — 鳍内Δth≈0.04, 刚体近似
            // 误差~0.002不可见, 鳍随体弯刚体拍动零剪切。
            float dzCq = czC - zLo;
            float cxCq = cbW4 * cxC + sbW4 * dzCq;
            float czCq = -sbW4 * cxC + cbW4 * dzCq + zLo;
            // 绕Y前后划(俯视可见) + 绕Z上下拍(侧视可见); 根关节y=体轴
            float cY = cos(aR), sY = sin(aR);
            float dx = mpos.x - cxCq;
            float dz = mpos.z - czCq;
            float x1 = cY * dx + sY * dz;
            float z1 = -sY * dx + cY * dz;
            float aZ = aR * 0.55;
            float cZ = cos(aZ), sZ = sin(aZ);
            float py2 = mpos.y;
            float x2 = cZ * x1 - sZ * py2;
            float y2 = sZ * x1 + cZ * py2;
            float foldK = 1.0 - 0.55 * foldT;   // 加速贴身: x向体轴压缩
            mpos.x = lerp(mpos.x, cxCq + x2 * foldK, finW);
            mpos.y = lerp(mpos.y, y2, finW);
            mpos.z = lerp(mpos.z, z1 + czCq, finW);
            // 法线同步(绕Y aR后绕Z aZ按finW混合): 旋转不改法线=垂直屏幕时
            // 剔除误判=鳍面缺色穿模(引擎内置鱼同款)
            float pnx1 = cY * mnor.x + sY * mnor.z;
            float pnz1 = -sY * mnor.x + cY * mnor.z;
            float pnx2 = cZ * pnx1 - sZ * mnor.y;
            float pny2 = sZ * pnx1 + cZ * mnor.y;
            mnor = normalize(lerp(mnor, float3(pnx2, pny2, pnz1), finW));
            mnorTrue = normalize(lerp(mnorTrue, float3(pnx2, pny2, pnz1), finW));
        }
    }
    // --- ③b 腹鳍摆动(#2034风主钦定"参考胸鳍实现"): 腹下成对鳍(窗=row7
    //     per物种检测对AABB并集)。窗=⑥b长腹丝同款四重窗(同为腹下内侧位
    //     成对鳍, 体顶点恒静止); 旋转结构与③胸鳍完全一致(绕Y前后划+绕Z×0.55
    //     上下拍+fold加速贴身+法线双轴同步), 鳍根关节C=(side×0.4×pelvX,
    //     腹缘y, 鳍窗z中心), 频率=物种pectHz(同③), 幅度0.5×胸鳍(从属层次),
    //     左右反相交替。窗判定用逆还原弯前原位xWin4/zWin4/opos.y。 ---
    if(aP7.x < 500.0){
        float zwP3 = smoothstep(aP7.x - 0.006, aP7.x + 0.003, zWin4)
                   * (1.0 - smoothstep(aP7.y - 0.003, aP7.y + 0.006, zWin4));
        float xwP3 = smoothstep(aP7.z * 0.25, aP7.z * 0.55, abs(xWin4))
                   * (1.0 - smoothstep(aP7.z * 1.02, aP7.z * 1.02 + 0.005,
                                       abs(xWin4)));
        float outP3 = 1.0 - smoothstep(aP4.y - 0.012, aP4.y + 0.004, opos.y);
        float finP3 = zwP3 * xwP3 * outP3;
        if(finP3 > 0.001){
            vMeshPos.z += 10.0;   // #2034鳍哨兵(FS剔除豁免)
            float sideP3 = (xWin4 >= 0.0) ? 1.0 : -1.0;
            float foldP3 = smoothstep(0.55, 1.45, beatET);   // 加速贴身
            float flP3 = sin(ph0T * ratioPT
                             + (sideP3 > 0.0 ? 0.0 : 3.14159));
            float pelvAmpP3 = lerp(0.26, 0.55, clamp(aP2.w, 0.0, 1.0))
                            * 2.4 * 0.5;   // 0.5×胸鳍(风主×2钦定同源基)
            float ampP3 = pelvAmpP3 * (0.34 + 0.46 * envT)
                        * lerp(1.0, 0.22, foldP3);
            float aR3 = flP3 * ampP3;
            float cxC3 = sideP3 * aP7.z * 0.4;   // 鳍根关节=腹面中外缘
            float cyC3 = aP4.y;                    // 鳍根高度=体腹缘
            float czC3 = (aP7.x + aP7.y) * 0.5;    // 鳍窗z中心
            // ★弯后pivot(#2034转弯扭曲根治, ③同款): pivot按其z处弯角变换到
            // 弯后空间 — 鳍随体弯刚体拍动零剪切(直接绕弯前pivot=鳍内剪切扭曲)
            float dzC3q = czC3 - zLo;
            float cxC3q = cbW4 * cxC3 + sbW4 * dzC3q;
            float czC3q = -sbW4 * cxC3 + cbW4 * dzC3q + zLo;
            // 绕Y前后划(俯视可见) + 绕Z上下拍(侧视可见), 与③胸鳍同构
            float cY3 = cos(aR3), sY3 = sin(aR3);
            float dx3 = mpos.x - cxC3q;
            float dz3 = mpos.z - czC3q;
            float x1_3 = cY3 * dx3 + sY3 * dz3;
            float z1_3 = -sY3 * dx3 + cY3 * dz3;
            float aZ3 = aR3 * 0.55;
            float cZ3 = cos(aZ3), sZ3 = sin(aZ3);
            float py3 = mpos.y - cyC3;
            float x2_3 = cZ3 * x1_3 - sZ3 * py3;
            float y2_3 = sZ3 * x1_3 + cZ3 * py3;
            float foldK3 = 1.0 - 0.55 * foldP3;    // 加速贴身: x向体轴压缩
            mpos.x = lerp(mpos.x, cxC3q + x2_3 * foldK3, finP3);
            mpos.y = lerp(mpos.y, y2_3 + cyC3, finP3);
            mpos.z = lerp(mpos.z, z1_3 + czC3q, finP3);
            // 法线同步(绕Y aR3后绕Z aZ3按finP3混合, ③同款)
            float pnx1_3 = cY3 * mnor.x + sY3 * mnor.z;
            float pnz1_3 = -sY3 * mnor.x + cY3 * mnor.z;
            float pnx2_3 = cZ3 * pnx1_3 - sZ3 * mnor.y;
            float pny2_3 = sZ3 * pnx1_3 + cZ3 * mnor.y;
            mnor = normalize(lerp(mnor, float3(pnx2_3, pny2_3, pnz1_3), finP3));
            mnorTrue = normalize(lerp(mnorTrue,
                                     float3(pnx2_3, pny2_3, pnz1_3), finP3));
        }
    }
    // --- ④ 膜窗(#8774五/六/八改): 判定一律zWin4/xWin4/opos.y(弯前原位)。
    //     wTop=背鳍窗(z前段0.34→0.62渐入=神仙前部硬鳍条区不摆, 尾柄前止);
    //     wBot=腹[0.28,0.46]+臀[0.56,尾]双窗; wCau=尾柄以远全y带尾膜窗
    //     (上下叶同权, 腹窗在尾柄互补交接)。 ---
    float softV4 = clamp(aP2.w, 0.0, 1.0);
    float topY4 = aP4.x, botY4 = aP4.y;
    float spanY4 = max(topY4 - botY4, 1e-3);
    float wTop = smoothstep(topY4 - 0.02 * spanY4, topY4 + 0.10 * spanY4,
                            opos.y)
               * smoothstep(zLo + 0.34 * zSp, zLo + 0.62 * zSp, zWin4)
               * (1.0 - smoothstep(aP0.w, zHi, zWin4));
    float zB4 = (zWin4 - zLo) / zSp;
    float wBotZ = smoothstep(0.28, 0.40, zB4)
                * (1.0 - smoothstep(0.46, 0.54, zB4))
                + smoothstep(0.56, 0.64, zB4);
    float wBot = 1.0 - smoothstep(botY4 - 0.10 * spanY4,
                                  botY4 + 0.02 * spanY4, opos.y)
               * wBotZ;
    float cauD4 = smoothstep(aP0.w - 0.03 * zSp, aP0.w + 0.02 * zSp, zWin4);
    float wCau = cauD4;
    wBot *= 1.0 - cauD4;
    if(wTop > 0.05 || wBot > 0.05 || wCau > 0.05)
        vMeshPos.z += 10.0;   // #2034鳍哨兵: 背/腹/尾膜域(FS剔除豁免)
    // 展向坐标sFin: 背/腹离体轮廓距离与尾区z超出距max融合(鳍条方向两语
    // 义); 体内sFin=0=鳍根段固着零摆(rootCone²)。
    float sFin = max(max(max(opos.y - topY4, 0.0),
                         max(botY4 - opos.y, 0.0)),
                     max(0.0, zWin4 - aP0.w));
    float rootCone = clamp(sFin / 0.05, 0.0, 1.0);
    // 连续侧向因子: 中线0(左右同相)→半宽±1(双丝满反相); 幅度不对称
    // 15%·wBot(成对腹膜右侧略大)=非镜像运动。x用逆还原原位(体波污染根治)。
    float sideMixF = clamp(xWin4 / max(aP2.y * 0.5, 1e-4), -1.0, 1.0);
    // x向柔性延伸波: 相位=局部体相位phT4 − 鳍条向滞后sFin·2.5 + 左右
    // 去同步1.8·wBot; 幅度=局部体波ampT×C(soft) — **旧版标定剖面**
    // (0.008+0.058·t^mix(1.3,1.95soft))×swayT(soft插值分布+物种sway分化,
    // 引擎通用剖面偏大1.3×不采用=防深度推膜加重) — 鳍内前后零相位差。
    // ★#2017方向终版: 主波**y向+幅度×0.25校准** — 实验链(x向: 细丝被推到
    //   体半宽(≈3%体长)深度后方遮挡=黑斑; z向: 屏水平伸缩过强; y向全幅
    //   0.035: 背鳍帆上下大拍违背v32静止语义) → y向安全(膜伸出向波动+膜根
    //   rootCone固着+法线同步+FS深度兜底=无穿插遮挡), 幅度×0.25=0.009
    //   (2%体长, 与尾膜慢波同量级): 背鳍帆轻微起伏/腹膜微摆, 柔性生命感
    //   层次=主波(体相位)+膜缘行波(1.5Hz)+尾膜慢波, 丝区柔性由⑥b承载。
    float ampT4s = (0.008 + 0.058 * pow(max(tT4, 1e-4),
                   lerp(1.30, 1.95, softV4))) * swayT;
    float phF = phT4 - sFin * 2.5 + sideMixF * 1.8 * wBot;
    float flowA4 = ampT4s * (0.75 + 0.95 * softV4) * 0.25;
    float wF4 = (wTop + wBot) * rootCone * rootCone
              * (1.0 + 0.15 * sideMixF * wBot);
    float uym4 = sin(phF) * flowA4 * wF4;
    mpos.y += uym4;
    // 膜缘行波(v35, 全速域): 1.5Hz·L/10.667尾向传播+相邻膜区反相=旗帜式
    // 涟波(行波非驻波=无干涉闪烁); y向侧视可见; 背腹反相(wTop-wBot)膜面
    // 波动, 沿鳍条sFin·2.0滞后(水拖); 幅度soft²(刚鳍≈0柔鳍满)。
    float kRipV = 6.2832 * 10.6667 / zSp;
    float phRip = uTime * 6.2832 * 1.5
                - kRipV * (zWin4 - zLo) - sFin * 2.0;
    float ampRip = softV4 * softV4 * 0.0045
                 * clamp(sFin / (0.10 * zSp), 0.0, 1.0);
    float uy4 = sin(phRip) * ampRip * (wTop - wBot);
    float uy_z4 = -cos(phRip) * kRipV * uy4;
    mpos.y += uy4;
    // 尾膜y慢波: 独立0.45/0.81包络(idle纱尾/斗鱼尾膜柔性飘动生命感不随
    // 体幅萎缩)×mix(1,0.75,stiff刚体种减); 幅度基=**旧版标定剖面**体波尾柄
    // 处幅值×effSwayV(物种sway分化), ×0.375×tailFlex(soft>0.5渐入=柔种
    // 专用)×tCau(根0尖1线性,v37钦定"从尾根波幅0线性过渡到尾尖最大")×wCau。
    if(wCau > 0.001){
        float tailFlex4 = smoothstep(0.50, 0.80, softV4);
        float ampPed4 = (0.008 + 0.058 * pow(pedT4, lerp(1.30, 1.95, softV4)))
                      * effSwayV
                      * lerp(0.45, 0.81, smoothstep(0.12, 1.25, beatET))
                      * lerp(1.0, 0.75, aP5.x);
        float tCau4 = clamp((zWin4 - aP0.w) / max(zHi - aP0.w, 1e-3),
                            0.0, 1.0);
        float uyC4 = sin(phRip) * ampPed4 * 0.375
                   * tailFlex4 * tCau4 * wCau;
        mpos.y += uyC4;
        uy_z4 += -cos(phRip) * kRipV * uyC4;
    }
    // 流波法线同步(#2013同源方法论: 雅可比逆转置一阶; #2017黑斑根治):
    // u=(0,u_y,0)沿z变化 → n'=(nx, ny, nz−u'_y·ny)只修nz分量;
    // mnor+mnorTrue双同步(#2013摆尾同款); 梯度取相位传播主项(窗梯度二阶忽略)。
    // 漏同步后果=#2013根因2同款: 直体法线令FS深背面剔除误判=膜面黑斑穿模。
    float phFz4 = -(lerp(3.20, 3.80, burstW4)
                  + 0.585 / max(1.0 - pedT4, 1e-3)) / zSp - 2.5;
    uy_z4 += cos(phF) * phFz4 * flowA4 * wF4;
    mnor.z -= uy_z4 * mnor.y;
    mnorTrue.z -= uy_z4 * mnorTrue.y;
    mnor = normalize(mnor);
    mnorTrue = normalize(mnorTrue);

    // ⑤ 眼球转动(#8774"鱼眼只转眼球"): 眼件中心球域权重窗(转动只作用于
    //    眼球半径内顶点, 眼窝体表>1.3R零扰动) + 速度相关注视:
    //    低速=扫视四周(慢速大角度yaw+微pitch), 巡航=注视游向前方,
    //    冲刺=锁定正前(增速收束)
    if(aP3.w > 0.0001){
        // ★v33(风主"慢速游动时鱼眼应该和idle时一样的行为"): 扫视门
        // 0.12~0.55→0.55~1.05 — 慢速巡游(beatET≈0.3~0.5)眼动满幅(与idle
        // 同款saccade扫视观察四周, 生物: 鱼游动中持续扫视环境), 仅快速
        // 巡航/冲刺(beatET>1.05)冻结注视正前(掠食冲刺专注语义)。
        float idleE = 1.0 - smoothstep(0.55, 1.05, beatET);
        float lockE = smoothstep(0.90, 1.50, beatET);
        // ★#8774三改: 眼动=**扫视+注视**(saccade模型) — 眼件(mesh独立
        // 部件)绕眼心刚体转动到注视方向后停留(真实鱼眼运动: 快速跳动
        // 10~100ms+注视保持0.5~3s), 低速扫视/巡航注视前方, 注视方向每段
        // hash随机(左右上下), 段间15%段时长快速插值=saccade跳动。
        // ★#8774v31(风主"鱼眼偶尔非常快速地抖动"根治, 双bug):
        //   ①时间翘曲: 旧版 sacRateE 随速度(idleE)连续变化且 tSacE=uTime×
        //     sacRateE ⇒ 相位∝绝对时间×时变率 — uTime大时(运行数分钟)速度
        //     包络的微小波动(beatET呼吸)使相位整段高速滑移(600s×0.01率变
        //     =6rad跳变), 加减速过渡期率扫0.25→1.1=眼位在过渡期极快振荡
        //     =「偶尔非常快速抖动」主根因。修: 率恒定0.9次/s(扫视频率本就
        //     该由幅度×idleE门控承载, idleE连续无跳变), 相位恒速零翘曲。
        //   ②段边界瞬跳: 旧版 yawE=yawSacE×fSacE, fSacE在段首从1瞬回0
        //     =眼从旧注视位瞬移回中心再爬向新位=每段一次1帧瞬跳。修:
        //     mix(h(i),h(i+1),fSacE) 连续插值 — 段尾=i+1位置=下段段首,
        //     全程连续(真实saccade: 保持→快跳→保持, 永不回中心)。
        float tSacE = uTime * 0.9 + seedN * 17.0;
        float iSacE = floor(tSacE);
        float fSacE = smoothstep(0.0, 0.15, frac(tSacE));
        float h1aE = frac(sin(iSacE * 12.9898 + seedN * 78.233) * 43758.5453);
        float h1bE = frac(sin((iSacE + 1.0) * 12.9898 + seedN * 78.233) * 43758.5453);
        float h2aE = frac(sin(iSacE * 39.343 + seedN * 12.233) * 24634.6345);
        float h2bE = frac(sin((iSacE + 1.0) * 39.343 + seedN * 12.233) * 24634.6345);
        // ★#8774七改(风主钦定): **仅idle扫视, 快速游动完全冻结** — idle
        // 纯saccade(风主实证"金龙鱼idle眼动很好"); idleE连续门控幅度。
        float yawSacE = lerp((h1aE - 0.5) * 1.5, (h1bE - 0.5) * 1.5, fSacE);
        float pitSacE = lerp((h2aE - 0.5) * 0.6, (h2bE - 0.5) * 0.6, fSacE);
        float yawE = yawSacE * idleE;
        float pitE = pitSacE * idleE;
        float cYE = cos(yawE), sYE = sin(yawE);
        float cPE = cos(pitE), sPE = sin(pitE);
        // 行波已由鱼群VS写过. 眼窗用减掉该位移的原位, 眼心再加同一条行波.
        float zLoW = -0.216;
        float zSpW = 0.432;
        float burstW = smoothstep(1.05, 1.70, beatET);
        float ampPowW = lerp(2.40, 1.90, burstW);
        float effortW = lerp(0.35, 1.0, smoothstep(0.15, 0.85, beatET));
        float aTailW = lerp(0.18, 0.26, burstW);
        float swayW = 0.85;
        int emW = (int)pdF(base+21);
        if(emW >= 0 && emW < uEmitterWindCount)
            swayW = clamp(emitters[emW].velParams.y, 0.0, 1.5) * 0.85;
        swayW *= 0.5;   // #2034: 引擎#2019摆尾幅度减半同步(眼窗逆还原同源)
        float kW = lerp(3.20, 3.80, burstW);
        float tVx = clamp((opos.z - zLoW) / zSpW, 0.0, 1.0);
        float ampVx = (0.008 + (aTailW - 0.008) * pow(max(tVx, 1e-4), ampPowW))
                    * effortW * (swayW / 0.85) * zSpW;
        float xPre = opos.x - sin(ph0T - tVx * kW) * ampVx;
        float2 dxE = float2(abs(xPre) - aP3.z, opos.y - aP3.y);
        float dzE = opos.z - aP3.x;
        float rE = length(float3(dxE, dzE));
        // #8774四改: 窗收窄(0.82/0.58×eyeR罩) — 眼件表面顶点满权重(转动
        // 满幅), 1.3罩半径外零扰动
        float wE = 1.0 - smoothstep(aP3.w * 0.58, aP3.w * 0.82, rE);
        if(wE > 0.0005){
            // yaw=绕y轴(瞳孔前后扫), pitch=绕x轴(上下看)
            float x1E = cYE * dxE.x + sYE * dzE;
            float z1E = -sYE * dxE.x + cYE * dzE;
            float y1E = cPE * dxE.y - sPE * z1E;
            float z2E = sPE * dxE.y + cPE * z1E;
            // ★#8774三改: 眼球旋转写回基准=眼心原位+眼心处行波位移
            // (dxT/dyT按眼心z求值) — 眼球随身体弯曲同步位移, 眼动=相对
            // 身体的转动(跟随语义)。
            float tEyeE = clamp((aP3.x - zLoW) / zSpW, 0.0, 1.0);
            float ampEyeE = (0.008 + (aTailW - 0.008) * pow(max(tEyeE, 1e-4), ampPowW))
                          * effortW * (swayW / 0.85) * zSpW;
            float phEyeE = ph0T - tEyeE * kW;
            float dxEyeE = sin(phEyeE) * ampEyeE;
            float dyEyeE = 0.0;
            float dzEyeE = -0.025 * (ampEyeE * kW) * (ampEyeE * kW)
                         * max(aP3.x - zLoW, 0.0);
            mpos.x = (sign(xPre) * (x1E + aP3.z) + dxEyeE) * wE
                   + mpos.x * (1.0 - wE);
            mpos.y = (y1E + aP3.y + dyEyeE) * wE + mpos.y * (1.0 - wE);
            mpos.z = (z2E + aP3.x + dzEyeE) * wE + mpos.z * (1.0 - wE);
        }
    }
    // ⑥ 金龙鱼嘴部短须: pitch绕须根R=(·, aP4.y, aP4.z)(须件zmax端=吻端
    //    附着点)刚体划扫 — 须尖y升降+z前后划(侧视主可见), 角度沿须长tB
    //    渐增(根固着尖柔性鞭梢), 弧长守恒零拉伸; 窗判定用opos。
    // ★#1948(风主#8942"嘴前须不摆"根治): 旧版位移主分量在x=左右侧扁轴=
    //    景深(侧视近不可见 — ⑥b长腹丝R17同教训: 窗修对后仍"毫无摆动"
    //    根因), 仅±0.006y微幅可辨=观感不摆。改pitch旋转: 须尖竖向划扫
    //    ≈±0.38rad×须长(≈38%须长, 侧视清晰); 慢时间基phSlowT×0.45
    //    (~0.5Hz缓慢漂动, v32出闪烁带教训) + 左右频率差6%+相位差1.6rad
    //    (各自独立漂动) + 沿须长滞后tB·1.4(柔性跟随) + 微x漂移0.004
    //    (斜视/俯仰视角3D生命感, 侧视近零)。
    if(aP4.w > 0.5){
        float zwB = 1.0 - smoothstep(aP4.z, aP4.z + 0.008, opos.z);
        float ywB = smoothstep(aP4.y - 0.06 * zSp, aP4.y, opos.y);
        float tB = clamp((aP4.z - opos.z) / max(aP4.z - zLo, 1e-3),
                         0.0, 1.0);              // 须根0→须尖1
        float wB = zwB * ywB * (0.15 + 0.85 * tB * tB);
        if(wB > 0.001){
            vMeshPos.z += 10.0;   // #2034鳍哨兵: 须域(FS剔除豁免)
            float sideB = (opos.x >= 0.0) ? 1.0 : -1.0;
            float phB = phSlowT * 0.45 * (1.0 + 0.06 * sideB)
                      - tB * 1.4 + sideB * 1.6;
            float aB = sin(phB) * 0.38 * (0.3 + 0.7 * swayT) * tB;
            float cPB = cos(aB), sPB = sin(aB);
            float dyB = mpos.y - aP4.y;
            float dzB = mpos.z - aP4.z;
            float nyB = cPB * dyB - sPB * dzB;
            float nzB = sPB * dyB + cPB * dzB;
            mpos.y = lerp(mpos.y, nyB + aP4.y, wB);
            mpos.z = lerp(mpos.z, nzB + aP4.z, wB);
            mpos.x += sin(phB - 0.8) * 0.004 * (0.3 + 0.7 * swayT) * wB;
        }
    }
    // ⑥b 长腹丝慢扫(#8774七改): 慈鲷/斗鱼腹鳍触须(神仙/七彩/红斗) —
    //    ①旧版AABB矩形窗(|x|<filX×1.05 + y<filY1)把腹壁/腹鳍膜整片卷进
    //    旋转窗(神仙丝件x∈[±0.008,±0.028]覆盖体侧半宽)=「疯狂扭曲变形」
    //    根因 → 丝件实际几何域四重判定窗: z窗丝AABB±边带 / y窗丝本体
    //    [filY0-ε,filY1+ε] / x窗[内缘25%渐入,外缘102%渐出] / 体外判定
    //    y<botY渐入(腹壁零权重);
    //    ②旧yaw绕Y旋转丝尖位移在x=景深轴, **侧视不可见**(R17窗修对后
    //    "毫无摆动"根因) → 改pitch绕X过丝根(filZ0,botY): 丝尖z向前后
    //    划扫(侧视主可见)+自然升降, 刚体旋转弧长守恒零拉伸;
    //    ③根部固着: 旋转角×tF²(丝根前缘焊死, 尖部满幅);
    //    ④慢频0.3×phSlowT(v32: 0.45→0.3, ~0.3Hz触觉划扫出闪烁带) + 左右频率差7%+相位差1.9rad
    //    非π镜像(去同步) + 微x漂移0.006(3D生命感)。
    if(aP5.y > 0.5){
        // 窗判定用逆还原弯前原位xWin4/zWin4(#8774二改铁律): 丝x窗域极窄
        // (±0.008~0.028) — 体波位移(±0.01~0.078)灌入opos.x=窗呼吸(顶点随
        // 摆尾进出窗=旋转权开合扭曲)统一化后穿模主因。
        float zwF2 = smoothstep(aP5.z - 0.006, aP5.z + 0.003, zWin4)
                   * (1.0 - smoothstep(aP5.w - 0.003, aP5.w + 0.006, zWin4));
        float ywF2 = smoothstep(aP6.x - 0.006, aP6.x + 0.003, opos.y)
                   * (1.0 - smoothstep(aP6.y - 0.003, aP6.y + 0.005, opos.y));
        float axF2 = abs(xWin4);
        float xwF2 = smoothstep(aP6.z * 0.25, aP6.z * 0.55, axF2)
                   * (1.0 - smoothstep(aP6.z * 1.02,
                                       aP6.z * 1.02 + 0.005, axF2));
        float outF2 = 1.0 - smoothstep(aP4.y - 0.012, aP4.y + 0.004, opos.y);
        float wF2 = zwF2 * ywF2 * xwF2 * outF2;
        if(wF2 > 0.001){
            vMeshPos.z += 10.0;   // #2034鳍哨兵: 长腹丝域(FS剔除豁免)
            float sideF2 = (xWin4 >= 0.0) ? 1.0 : -1.0;
            float tF2 = clamp((zWin4 - aP5.z) / max(aP5.w - aP5.z, 1e-3),
                              0.0, 1.0);          // 根0→尖1(丝斜置≈z分数)
            // ★v32: 慢频0.45→0.3×phSlowT — 腹丝慢扫落出闪烁敏感带
            // (红斗0.59/神仙0.32Hz「缓慢划扫」), 光影跳变根治配套。
            float phF2 = phSlowT * 0.3 * (1.0 + 0.07 * sideF2)
                       - tF2 * 2.2 + sideF2 * 1.9;
            float aF2 = sin(phF2) * 0.38 * (0.55 + 0.45 * envT) * tF2 * tF2;
            // ★#8774七改: pitch绕丝根P=(·, botY, filZ0)刚体扫 — 丝尖z向
            // 前后划(侧视可见), 弧长守恒零拉伸; 根部(dy,dz≈0)零位移固着。
            float yP2 = aP4.y;                   // 丝根高度=体底腹缘
            float cP2 = cos(aF2), sP2 = sin(aF2);
            float dyF2 = mpos.y - yP2;
            float dzF2 = mpos.z - aP5.z;
            float nyF2 = cP2 * dyF2 - sP2 * dzF2;
            float nzF2 = sP2 * dyF2 + cP2 * dzF2;
            mpos.y = lerp(mpos.y, nyF2 + yP2, wF2);
            mpos.z = lerp(mpos.z, nzF2 + aP5.z, wF2);
            mpos.x += sin(phF2 - sideF2 * 1.9) * 0.006 * tF2 * wF2;
        }
    }
    // ★v5(#8774复检"柔尾看不出+自定义蓝显示红"根治): vColor.rgb编码
    //   **破产** — 主VS链(applyUserColor/经典色)在本注入点之后重写vColor
    //   → 编码被覆盖: 自定义模式FS收到用户色(B分量≈1被当hue=红), 光影
    //   相位恒定(=柔尾光影失效)。删除编码; FS改自算: 相位=uTime×物种
    //   swimHz+vSeed, 包络=|vVel|/巡航速(物理量), hue=直接从vColor.rgb
    //   (主链写入的用户色)提取。
}
