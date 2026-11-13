// ============================================================================
// fs_smoke_march.hlsl — #2669 烟雾全屏体积raymarch (独立于天空云层)
//
// ps_clouds(产品验证的云层渲染)的密度链/光照链完整移植, px近景域标定:
//   密度 = splat合并场(BioGrid粒子影响范围) × wb覆盖纹理(fbm锐化+morph
//          crossfade演化+风锁定=花椰菜轮廓源, 云层三机制直译) →
//          PW细胞自侵蚀 remap(n,-(1-e),1) → coverage门 remap(base,1-wc,1)
//          ×min(wc,0.35) → detail侵蚀(r叶PW+高度反转) → 高度pow底密顶絮
//   (云层花椰菜多瓣形态学=这条链产生; 旧在splat端低分辨率场侵蚀=形态缺失根因)
//   光照 = 光od锥形5步+远点采样smokeShape(与视密度同源=明暗一致) →
//          双Beer·Powder → 三叶max HG原式相位+银边窄叶 → 直射×6主导 →
//          环境=天空色×1.3混灰/地面反弹暗棕 按skyVis竖直自遮蔽混合 →
//          能量守恒积分 Lacc+=T·(amb+beersT·sun·phase)·(1-dT)
//   合成 = premult over: acc+bg·T (alpha=1-T严格一致)
// ============================================================================
Texture3D<float4> fieldT : register(t47);  // 烟雾3D密度场(kTSmokeField; 演化后ping)
Texture3D<float4> noiseT : register(t48);   // 天空云噪声3D 128³+mip(kTSmokeNoise桥接共享)
Texture2D<float4> waterT : register(t49);   // (#12902七⑩)已废: 旧2D水面mask(3D海面水平面判断不再采样; 绑定保留防槽位漂移)
SamplerState sampF : register(s0);          // linear+clamp
SamplerState sampN : register(s1);          // linear+wrap

cbuffer SmokeCloudCB : register(b1) {
    float4 uGrid;    // xyz=体素数, w=unused
    float4 uDomain;  // xyz=域半尺寸px, w=dt
    float4 uInject;  // x=kIn, y=发射器数, z=vfxA密度滑条, w=vfxB
    float4 uEvolve;  // x=风X, y=风Y, z=升腾, w=交互画笔
    float4 uMouse;   // x=morph相位速度(云组变化), y=未用, z=stamp数, w=动画钟
    float4 uSun;     // xyz=太阳方向(Y上), w=太阳强度
    float4 uSunCol;  // rgb=太阳色, w=dayF
    float4 uAmb;     // rgb=环境光, w=闪电加成
    float4 uMarch;   // x=噪声就绪, y=march步数(分级), z=云组szHi, w=volRT高
    float4 splats[32];    // #2669轨迹stamp: xyz=球心世界px, w=半径px
    float4 uStampAmp[8];  // 32 stamp幅(4/float4; ∝划过间距=速度无关沉积)
    float4 uStampCol;     // rgb=轨迹生成色(当前变体自定义/经典色), w=未用
    float4 uWaterRect[2]; // (#12795)水面mask矩形: 0=(cx,cy,halfW,halfH)
                          // 1=(cosR,sinR,active,未用); 世界px→屏幕frag→旋转
};

struct PS_IN {
    float4 pos : SV_POSITION;
    float2 uv : TEXCOORD0;
};

// HG相位原式(ps_clouds同款未归一, 直译光照链量级才能与参考一致)
float skHG(float cosT, float g) {
    return 0.0795775 * (1.0 - g * g)
         / pow(1.0 + g * g - 2.0 * g * cosT, 1.5);
}

float skRemap(float v, float l0, float l1, float o0, float o1) {
    float t = saturate((v - l0) / max(l1 - l0, 1e-4));
    return o0 + t * (o1 - o0);
}

// 网格密度采样(世界px→uvw); 域外=0
float4 fieldAt(float3 wp) {
    float3 uvw = (wp + uDomain.xyz) / (uDomain.xyz * 2.0);
    if (any(uvw < 0.0) || any(uvw > 1.0)) return 0.0;
    return fieldT.SampleLevel(sampF, uvw, 0);
}

// (#12902七⑩风主终裁定)3D海洋水面下无烟: 海面=世界y水平面(uWaterRect[0].x
// =CPU传RT半高×(1-2×水面顶v)), wp.y<海面y=3D水下→密度0(步进skip)。
// 无海洋/无水面mask(uWaterRect[1].z=0)则无限制。
// 旧2D屏幕mask矩形裁剪(wp→屏幕frag→mask采样)=屏幕水线以下全裁, 近海面
// 上方3D空间的烟也被裁=残缺区形状随mask的狗屎根因, 已彻底废除
bool underOcean(float3 wp) {
    return uWaterRect[1].z > 0.5 && wp.y < uWaterRect[0].x;
}

// 烟雾密度链(ps_clouds cloudShape完整移植, px域标定):
// splat合并场(哪里有烟) → ×lobes瓣场(PW r团簇=花椰菜轮廓源) → PW细胞自侵蚀 →
// coverage门 → detail侵蚀(高度反转) → 高度pow。hf=域内竖向0..1(底密顶絮)。
// 基础细胞域720px周期(worley12→细胞~60px); detail域400px; lobes域600px。
float smokeShape(float3 wp, float lod, float hf) {
    int svSel = (int)(uMouse.y + 0.5);
    // (#12797)覆盖率(vfxB, 云层coverage同语义): 门控场密度→可见烟比例;
    // 0=只余最浓核残丝, 1.5=全场覆盖(旧splat半径缩放语义已移除)
    float volK = saturate(uInject.w / 1.5);
    float covK = lerp(0.30, 1.45, volK);
    bool steamGrp = (svSel == 2 || svSel == 5);   // sv2蒸气/sv5热汽=同材质
    // ── sv3雾气=贴地薄纱(独立形状链, 早退) ──
    // 静态粒子沉积稳态∝重叠数→饱和(1.35帽): 直接dens柔门限→统一轻透幅度;
    // 完全绕过云雕刻链(coverage门+PW细胞+detail=积云形态学, 雾被雕成
    // 积云排根因); 760px低频噪声只做大尺度起伏(雾无瓣/无细胞结构);
    // 幅度0.10: od≈d×extK×160px厚带≈1.2→T≈0.30纱幕半透
    float4 fv0 = fieldAt(wp);   // 粗判+warp后精采双用途(性能: 空区零morph采样)
    if (svSel == 3) {
        float dens = min(fv0.w, 1.35);
        // y域×2拉伸=柔缓billow柱状起伏(纯平面白涂 smear 根因消)
        float m = noiseT.SampleLevel(sampN,
            wp * float3(1.0 / 420.0, 1.0 / 840.0, 1.0 / 420.0), lod).r;
        float gate = skRemap(dens * covK, 0.10, 0.65, 0.0, 1.0);
        return gate * lerp(0.30, 1.0, m) * 0.024;
    }
    if (fv0.w <= 0.02) return 0.0;
    // 域180px: 瓣特征~60px=团内碎瓣花椰菜(旧300px瓣~100px太大=圆弧平滑泼溅
    // 贴纸根因; 云层weather特征尺度≈云团尺度同构→我们团~150-350px配60px碎瓣)
    // 纹理域风锁定(云层L120同构)形态随体
    float2 wq = (wp.xy - uEvolve.xy * uMouse.w) * (1.0 / 180.0);
    // morph演化(云层L136-142直译: 双偏移场cos包络crossfade=天气图重组;
    // uMouse.x=morph相位速度(云组vfxC变化速度×0.5标定), 0=冻结)
    // (#12902九④)A/B场采样坐标各自±漂移(乘uMouse.x守恒0=冻结语义): 八期
    // 双固定场=变化速度1时1Hz A↔B钟摆往复; 场自身域漂移(0.03/s≈10px)+
    // crossfade=回到同包络相位时形态已前移, 演化连续无周期; A/B反向漂移
    // 进一步打散对称
    float mfade = 0.5 - 0.5 * cos(uMouse.w * uMouse.x * 6.2831853);
    float2 mdq = uMouse.w * uMouse.x * float2(0.030, 0.017);
    float2 morphA = float2(
        noiseT.SampleLevel(sampN, float3(wq * 0.55 + mdq + 5.2, 0.37), 0).r,
        noiseT.SampleLevel(sampN, float3(wq * 0.55 + mdq + 9.7, 0.37), 0).r) - 0.63;
    float2 morphB = float2(
        noiseT.SampleLevel(sampN, float3(wq * 0.55 - mdq + 77.3, 0.37), 0).r,
        noiseT.SampleLevel(sampN, float3(wq * 0.55 - mdq + 41.9, 0.37), 0).r) - 0.63;
    float2 mOff = lerp(morphA, morphB, mfade);
    // (#12902七①)密度场warp(云层wdq=(wq+morph*0.8)直译): 烟团轮廓=splat堆积
    // 形态, morph必须作用于场采样坐标才有"云演化"级形态重组(旧版只warp
    // 瓣/细胞/detail噪声相位=轮廓静止=变化速度毫无效果根因)。
    // 0.8×wq域(180px)直译但幅度收敛60px(144px≈团尺度全幅=剪切变形放射感;
    // 60px=明显形态重组不破坏团簇)
    // (#12902七⑨)warp边缘衰减: warp偏移把采样点推出密度区/场域=团缘残缺
    // 硬边根因 — 距域边60px内幅度线性归零(warp只重组内部形态, 不制造边界)
    float2 warpEd = saturate(min(uDomain.xy - abs(wp.xy), 60.0) / 60.0);
    float warpK = min(warpEd.x, warpEd.y);
    float dens = min(fieldAt(
        float3(wp.xy + mOff * 60.0 * warpK, wp.z)).w, 1.35);
    if (dens <= 0.02) return 0.0;
    float2 wq2 = wq + mOff * 0.8;
    // lobes=PW团簇瓣场(r μ0.63): 起伏调制coverage; mip0 crisp采样(旧mip1
    // 柔化=轮廓羽状糊边根因); 谷地深切割出团内裂隙明暗结构
    float4 wT = noiseT.SampleLevel(sampN, float3(wq2, 0.63), 0);
    float lobes = saturate((wT.r - 0.35) * 4.0);
    // coverage量级对齐云层滑条0.45×wb + **高度分带切割**(真实积云形态:
    // 底部连续基座hf<0.15不切/顶部花椰菜碎瓣冠hf>0.55全雕; 旧z向贯穿切割
    // →瓣间透亮bg=对比反向成泡沫贴片, 真实瓣间深缝看到的是背光云壁=暗)
    // per-variant: sv1乌云地板0.85密实无洞(雨云=高coverage云, 云层cov→1
    // 无洞标定L189; 0.55仍切30%洞→洞缘beers爆亮=UFO中心光球根因);
    // sv1乌云直射×0.6(雨云吸收多散射少, 薄缘beers白环压暗=消UFO灯)
    // sv2蒸气轻透: wcBase×0.57(蒸气=稀薄水汽, 高coverage云门→厚实白团
    // =泡沫感; 低门幅→薄透绒团, 底图隐约透出=蒸汽语义)
    float wcBase = saturate(dens * (steamGrp ? 0.20 : 0.35) * covK);
    // sv2/sv5蒸气0.90: 柱连续+轻雕(popcorn圆瓣轮廓根因=瓣调制过强)
    float lobeFloor = (svSel == 1) ? 0.75
                    : (svSel == 3 || steamGrp) ? 0.90 : 0.06;
    float wc = lerp(wcBase, wcBase * lerp(lobeFloor, 1.0, lobes),
                    smoothstep(steamGrp ? 0.05
                             : (svSel == 4) ? 0.10 : 0.15,
                               steamGrp ? 0.40
                             : (svSel == 4) ? 0.40 : 0.55, hf));
    if (wc <= 0.012) return 0.0;
    // (#12623⑤)白云低空=云海波峰(参考f2332: 连绵波峰波谷+翻涌): 大尺度
    // 640px主波+230px次级波门控coverage(波谷削减→波峰带连绵); 波相位随
    // 域漂移×uMouse.x(变化速度联动, 0=冻结)反向异速滚动=波峰翻涌; 低空带
    // hN0.16-0.42过渡=高处恢复普通团云不扰顶部发射
    if (svSel == 0) {
        float hN0 = (wp.y + uDomain.y) / (uDomain.y * 2.0);
        float seaK = 1.0 - smoothstep(0.16, 0.42, hN0);
        if (seaK > 0.001) {
            float2 roll = uEvolve.xy * uMouse.w * uMouse.x / 640.0;
            float wv = noiseT.SampleLevel(sampN, float3(
                wp.xz * (1.0 / 640.0) + roll * 0.5, 0.53), 0).r * 0.62
                     + noiseT.SampleLevel(sampN, float3(
                wp.xz * (1.0 / 230.0) - roll * 1.9, 0.71), 0).r * 0.38;
            float wave = smoothstep(0.40, 0.68, wv);
            wc *= lerp(1.0, 0.22 + wave * 1.10, seaK * 0.72);
        }
    }
    // 基础形状: PW细胞自侵蚀(ps_clouds L168-171同构); 域420px→细胞~35px:
    // 团~120px覆3-4细胞雕团面碎瓣(旧720域60px细胞仅2个/团=表面无雕刻=
    // 光滑椭圆泡沫团根因; 云层细胞尺度≈云团/2同构出花椰菜面)
    float3 nq = wp * (1.0 / 420.0);
    nq.xy += mOff * 0.45;   // (#12623①)基础细胞域随morph重组=表面花椰菜重排
                            // (仅lobes瓣morph在实心团稳态下不可感=变化速度无效
                            // 根因; 细胞边界移动=全形态可见演化)
    if (steamGrp) nq.y *= 0.55;   // sv2/sv5蒸气竖向拉伸细胞420→764px=垂直须缕
    float4 nT = noiseT.SampleLevel(sampN, nq, lod);
    float n = nT.r;
    float e = nT.g * 0.625 + nT.b * 0.25 + nT.a * 0.125;
    float base = skRemap(n, -(1.0 - e), 1.0, 0.0, 1.0);
    // (#12902七④)gEnv竖向包络彻底删除: 任何以**全屏hf**为基准的竖向窗
    // 都会随机裁切用户任意摆放的烟体(posY/半径任意→hf分布全域) — 顶蚀
    // 窗吃掉烟体上部=横带压缩(长条形根因之三)。平底凸顶形态由detail
    // 高度反转(底侵蚀)+高度pow承担; hf仅用于光照ambSkyK/侵蚀幅度调制
    // (#12902七②终极根因)vs_smoke_tri uv.y翻转为像素同向+PSMain wxy.y=
    // (uv.y-0.5): 屏幕顶=世界y+(全链同向, S3/S3b恒等无翻转)
    // coverage门(ps_clouds L242/246同式: base入remap门限1-wc)
    base = skRemap(base, 1.0 - wc, 1.0, 0.0, 1.0);
    // 幅度封顶0.6(云层0.35按km程标定; 我们近景程~80px, d均值~0.15→od仅3=
    // 整团都在薄缘亮区=发光棉球+亮边环绕贴纸根因; ×补偿→核心od≈8暗核/
    // 缘od<1窄亮环/中间od2-6明暗带并存)
    // 幅度封顶0.42+extK0.15组合标定: 核心od≈4-6穿透带(beersT明暗带存活)
    // 而非≫1全闷平涂; 云层原值0.35按km程, 我们近景程~160px斜程补偿
    // sv2/sv5蒸气幅度帽0.26: 小紧凑团每视线od≫1→alpha恒1=Lacc饱和blown蛋
    // 根因; 帽降→T保持0.3-0.6(轻透+beersT明暗带存活)
    base *= min(wc, steamGrp ? 0.34 : 0.42);
    // detail侵蚀(ps_clouds L253-269同构); 域200px=base420×1/2.1(偏移log2(2.1)
    // =1.07按域比例换算), 细胞~17px crisp细侵蚀雕花椰菜绒缘;
    // sv1乌云域280px絮更大块(200px细碎在暗团上=喷砂颗粒感)
    // sv3雾气320px大细胞柔侵蚀(17px细胞在雾面=毛毡颗粒感根因)
    float qdScale = (svSel == 1) ? 280.0 : (svSel == 3) ? 320.0 : 200.0;
    float3 qd = wp * (1.0 / qdScale);
    qd.xy += mOff * 0.9;   // (#12623①)detail域同morph(绒缘碎瓣演化)
    if (steamGrp) qd.y *= 0.55;     // sv2/sv5蒸气detail同拉伸=竖向细须缕
    float4 dT = noiseT.SampleLevel(sampN, qd, lod + 1.07 + log2(qdScale / 200.0));
    float det = dT.r * 0.625 + dT.g * 0.25 + dT.b * 0.125;
    det = lerp(det, 1.0 - det, saturate(hf * 4.0));
    // 侵蚀幅度随wc边缘度: 边缘带强侵蚀雕碎瓣轮廓(轮廓=alpha边界, 实心团
    // 内部od≫1平涂是厚实体物理必然, 立体感唯一来源=碎瓣轮廓+方向性亮环
    // 不对称; 内部弱化保实体), 基系数0.55=detailAmp1.375在云层认可带内
    // sv1乌云侵蚀×0.6: 顶部塔状平滑(暗团上碎雕刻=亮噪点颗粒雪花感)
    float edgeK = lerp(1.5, 0.6, saturate(wc / 0.35))
                * ((svSel == 1) ? 0.6 : steamGrp ? 0.8
                : (svSel == 3) ? 0.7 : (svSel == 4) ? 1.3 : 1.0);
    base = skRemap(base, det * 0.50 * hf * edgeK, 1.0, 0.0, 1.0);
    // 高度pow(底致密顶絮); sv2/sv5蒸气恒1.0(柱均匀密度, 消上重下轻);
    // sv3雾气0.75软剖面(云层1.3@底均匀压制=水平硬切线根因)
    return pow(saturate(base), steamGrp ? 1.0
           : (svSel == 3) ? 0.75 : ((1.0 - hf) * 0.8 + 0.5));
}

float4 PSMain(PS_IN i) : SV_Target {   // 粒子管线入口=PSMain
    // (#12902七②终极根因)vs_smoke_tri全屏三角: clip y+1=屏幕顶对应uv.y=1
    // → 屏幕顶uv.y=1。旧(0.5-uv.y)映射→屏幕顶=世界y负=**march屏幕y整体镜像**
    // (交互烟带位置镜像/白云emitter竖位镜像/hf上下颠倒/rd.y与sunDir反向)。
    // 修正: 屏幕顶=世界y+(uv.y-0.5); x向无镜像(uv.x=0=clip x-1=左)不变
    float2 wxy = float2(i.uv.x - 0.5, i.uv.y - 0.5)
               * float2(uWaterRect[1].w, uStampCol.w) * 2.0;
    float wz = uDomain.z;
    const int K = clamp((int)uMarch.y, 4, 24);
    // (#12902七⑦)视线垂直化rd=(0,0,1): 旧伪FOV rd.xy∝像素位置(边缘视线斜穿
    // ~82°) — 薄密度层内视线xy路径=径向~1.1×RT半宽(边缘560px)=密度沿径向
    // 涂抹=「图片中心放射样」根因; 云层ps_clouds亦为层垂直march(渲染方式
    // 对齐=风主#12902③诉求)。相位cosT用垂直视线, 方向性明暗由sunDir+锥形
    // 光od采样提供。
    float3 rd = float3(0.0, 0.0, 1.0);
    float dz = (wz * 2.0) / (float)K;   // 垂直步长恒定(z覆盖±wz域)
    float3 sunDir = normalize(uSun.xyz + float3(1e-5, 1e-5, 0.0));

    // ── 光照三色(ps_clouds L345-382直译) ──
    float sunUp = smoothstep(-0.14, 0.04, sunDir.y);
    // 晨昏因子(ps_clouds L353直译: 太阳越低金边越强)
    float duskRim = (1.0 - smoothstep(0.06, 0.50, sunDir.y)) * sunUp;
    // 场景亮度耦合: 无天空快照时weather默认白天太阳(dayF=1)与傍晚底图不符
    // =冷白贴边光晕贴纸感根因; 暗环境⇒低太阳(物理一致), 并按暗度暖化压蓝绿
    float sceneK = clamp(length(uAmb.rgb) * 2.4, 0.25, 1.0);
    float duskK = max(duskRim, 1.0 - sceneK);
    float3 sunWarm = uSunCol.rgb;
    sunWarm.g *= 1.0 - 0.55 * duskK;
    sunWarm.b *= 1.0 - 0.85 * duskK;
    float3 atmoSun = sunWarm * lerp(5.0, 6.0, duskK) * sunUp * uSun.w * sceneK;
    // sv1乌云直射×0.15+银边禁用(雨云内部几乎无光; 0.6下银边叶×4.5dusk在
    // cosT≈sunDir.z≈0.9薄缘仍爆白球=UFO灯, 真实雨云轮廓无银边)
    // sv2蒸气直射×0.40(稀薄水汽弱散射; 逆光cosT≈1全场命中银边叶HG(0.92)=
    // 108×dusk4.5=整柱银边区爆白根因)
    bool sv1Cloud = (abs(uMouse.y - 1.0) < 0.5);
    int svM = (int)(uMouse.y + 0.5);
    bool svSteam = (svM == 2 || svM == 5);   // 蒸汽车组(轻透材质同sv2)
    atmoSun *= sv1Cloud ? 0.15 : (svSteam ? 0.40 : (svM == 3 ? 0.08 : 1.0));
    // 天空环境×0.8(向光/背光侧直射带对比: 云层标定sun:amb≈8:1, 旧amb1.2
    // 使直射/amb≈0.3=内部明暗带弱=平涂感; 团实心od≫1时直射带是唯一立体
    // 感来源——顶部光路短beersT大亮/底部光路长暗)
    float3 ambS = uAmb.rgb * 0.8;
    ambS = lerp(ambS, float3(length(ambS), length(ambS), length(ambS)), 0.5);
    static const float3 kGndAlbedo = float3(0.27, 0.19, 0.03);
    float3 gndS = uAmb.rgb * 0.25;                          // 地面反弹暗棕
    float3 atmoGnd = lerp(gndS, kGndAlbedo * length(gndS), 0.5);

    // 相位: 三叶max HG原式+银边窄叶(ps_clouds L416-429直译; cosT=dot(rd,L)
    // 随像素变=同云层逐视线方向的空间明暗分异)
    float cosT = dot(rd, sunDir);
    float gMid = clamp(0.4 - 1.4 * sunDir.y, -0.95, 0.95);
    float phase = max(max(skHG(cosT, 0.6), skHG(cosT, gMid)),
                      skHG(cosT, -0.2));
    // 银边窄叶(傍晚增益×4.5; sv1乌云禁用——内部直射近零时薄缘孤立爆亮球
    // =UFO灯, 真实雨云轮廓无银边)
    // sv2蒸气phase硬帽3.5: HG在cosT→1非物理发散(多散射+粒子尺度截断),
    // 烟柱小且逆光全场cosT≈1→不限帽整柱爆白
    phase += skHG(cosT, 0.92) * (1.0 + 3.5 * duskRim)
           * (sv1Cloud ? 0.0 : 1.0);
    if (svSteam) phase = min(phase, 3.5);
    if (svM == 3) phase = min(phase, 2.0);   // 雾: 正向散射叶更弱(暮雾无直射)

    // 消光标定(px域): 云层L448 densGain曲线原样; 基准0.15配合幅度0.42→
    // 核心od≈4-6(光od进穿透带出明暗带; 更高则实心平涂)
    // (#12791/#12623③)密度滑条vfxA全幅线性: 旧地板0.30=密度0仍厚不透明
    // 根因; 0→extK=0完全不可见, 0.5→od÷3=半透, 1.5=原满浓度
    float densityK = saturate(uInject.z / 1.5);
    float densGain = lerp(1.0, 4.0, smoothstep(0.5, 1.0, densityK));
    float extK = 0.15 * densityK * densGain;

    // 步距→mip(ps_clouds L460同式: 基础texel=420/128=3.28px)
    float mip = max(0.0, log2(dz * 1.4 / 3.281));

    // 静态空间抖动起点(ps_clouds同款去带状; 沿rd偏移在循环内消费)
    // (#12623③)全局×0.5: 高频抖动×detail侵蚀在暗部(amb主导区)=逐像素od
    // 差异=沙纸噪点根因; High档24步dz≈7px带状风险低, 减抖动换平滑
    float ign = frac(sin(dot(i.uv * 913.7, float2(12.9898, 78.233))) * 43758.5453);
    ign *= 0.5;

    float T = 1.0;
    float3 Lacc = 0;
    // (#12902七③)累进变步长(云层L483直译: 黄金比低差异序列逐步抖动去行相干
    // — 恒定步长下同一图像行rd相同→采样相位沿行相干→体素/细胞周期噪声被
    // 拉直=暗部摩尔纹/横纹根因; 步长系数均值1.0总程不变, per-pixel静态ign
    // 帧间稳定)
    float tAcc = dz * ign;
    [loop] for (int k = 0; k < K; k++) {
        // 沿rd步进: 起点屏幕平面z=-wz+静态抖动, 步长黄金比变步(云层同款)
        float3 wp = float3(wxy, -wz) + rd * tAcc;
        tAcc += dz * (0.82 + 0.36 * frac(ign * 7.31 + (float)k * 0.618034));
        // hf=域内竖向0..1(底密顶絮剖面)
        float hf = saturate((wp.y + uDomain.y) / (uDomain.y * 2.0));
        float d = smokeShape(wp, mip, hf);
        if (d <= 0.005) continue;
        // (#12902七⑩)3D海洋水面下无烟(海面世界y水平面比较)
        if (underOcean(wp)) continue;
        // 变体色: splat场rgb/a(splat端per-variant albedo: 乌云暗灰/毒气黄绿/…)
        float4 fCol = fieldAt(wp);
        float3 albedo = fCol.rgb / max(fCol.w, 1e-4);
        // 光od: 锥形5步+远点采样smokeShape(视/光同源=明暗结构一致)。
        // 云层物理一致标度(L298/L315): ls=thick/64≈1.6%层厚, od=extK·cd·ls·3
        // →od_light≈3-5进beersT活跃带(瓣间明暗结构源; 旧ls=8px=5%层厚→
        // od_light≈15≫6→beersT≈0内部零直射变化=均匀平涂泡沫根因)
        float ls = 2.5;
        float cd = 0.0;
        static const float3 kRV[6] = {
            float3(0.0, 0.0, 0.0),
            float3(-0.506, -0.036, -0.862), float3(-0.325, -0.946, 0.014),
            float3(0.090, -0.274, 0.958),   float3(0.281, 0.424, -0.861),
            float3(-0.169, 0.147, 0.975) };
        float hfL = hf;
        [loop] for (int j = 1; j < 6; j++) {
            // 锥形扩散(ps_clouds L303原式: sp+=L·ls+kRV·ls·i, 无缩减系数)
            float3 sp = wp + sunDir * ls + kRV[j] * ls * (float)j;
            cd += smokeShape(sp, mip, saturate((sp.y + uDomain.y) / (uDomain.y * 2.0)));
        }
        // sv2/sv5蒸气远点45px(×18的2.5倍): 柱尺度自遮蔽——逆光时核被柱体
        // 自身挡光→核暗缘亮结构(18px只看局部=整柱无影=均匀发光根因)
        float3 dp = wp + sunDir * (ls * (svSteam ? 45.0 : 18.0));
        cd += smokeShape(dp, mip, saturate((dp.y + uDomain.y) / (uDomain.y * 2.0)));
        float od = extK * cd * ls * 3.0;   // 云层L315物理一致: od=extK·cd·ls·3(消光同标度)
        // 双Beer·Powder(ps_clouds原式: 薄缘od<1亮环/厚体od>3暗核)
        // sv3雾: 双B-P在薄场恒od_light≈0.2→beersT恒0.5峰值=直射glow不稳;
        // 雾内光=多个散射漫射场→固定漫射值(浓区略暗)
        float beersT = 2.0 * exp(-od) * (1.0 - exp(-od * 2.0));
        if (svM == 3) beersT = lerp(0.50, 0.22, saturate(d * 3.0));
        // 环境: 地面反弹→天空环境 按高度混合(ps_clouds L471直译);
        // sv1乌云AO近似: amb×lerp(0.5,1,beersT)——瓣间缝隙被周围云体遮蔽
        // →光od大beersT小→暗/暴露瓣缘→亮(乌云立体感来源; 团内hf范围窄
        // amb渐变弱, 直射×0.15后需AO补明暗)
        // sv3雾气贴地: 天空光主导(雾全露天空下, 地面反弹仅6%——旧18%棕
        // 混入=奶油暖调贡献之一)
        float ambSkyK = (svM == 3) ? max(smoothstep(0.0, 1.0, hf), 0.94)
                                   : smoothstep(0.0, 1.0, hf);
        float3 amb = lerp(atmoGnd, ambS, ambSkyK);
        amb *= sv1Cloud ? lerp(0.5, 1.0, beersT) : 1.0;
        // 能量守恒积分(ps_clouds L474-476原式; ×albedo=变体色)
        float dT = exp(-d * extK * dz);
        Lacc += T * albedo * (amb + beersT * atmoSun * phase
                              + uAmb.www * 0.6) * (1.0 - dT);
        T *= dT;
        if (T < 0.02) break;
    }
    float alpha = 1.0 - T;
    if (alpha < 0.003) return 0;
    // HDR软限: luma基压缩(逐通道各自Reinhard会白化高亮区色相=自定义色
    // 只在阴影区可见的根因; 全通道同一缩放因子=色度守恒, 云层白烟无感,
    // 有色烟雾色调全程保持)
    float lumK = dot(Lacc, float3(0.299, 0.587, 0.114));
    Lacc *= 1.0 / (1.0 + 0.5 * lumK);
    return float4(Lacc, alpha);   // premult over: acc + bg·T (能量守恒)
}
